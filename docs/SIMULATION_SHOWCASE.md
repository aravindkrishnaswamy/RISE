# Simulation showcase scenes

2026-11-27 to 2026-12-02, on `master`. Solver versions: `liquid.mac` m7m.1 (with the inflow sources and drains),
`cloth.shell` m3a.9 (2026-11-28: still air by default and `silk-charmeuse`) for the `conjurer`, `honey` and `cascade` finals below; `unveiling`'s final is m3a.10 (its m3a.9 bake failed; the m3a.10 solver fix changes no frame of the others, but the version makes their caches stale by key, see its section) and `hearth`'s is not part of that re-bake, `rigid.bodies` m6.2 (with coupling surfaces on analytic bodies), `fire.methane` version 4.
**cloth.shell m3a.11 (2026-11-29): every showcase cloth cache is stale by key** (the inclined-plate air model with added
mass is the new default; [contract](SIMULATION_SOLVER_CONTRACT.md) Appendix C): `unveiling`, `conjurer` and `hearth`'s pennant
bake to new frames and are not re-baked or re-rendered here; `honey`'s linen and `cascade`'s canvas (implicitly coupled, so
m3a.10's air in the linear model) would bake the frames of m3a.10 under the new key (checked on
`scenes/Tests/Simulation/liquid_honey_cloth.RISEscene`: cloth and liquid frames equal by content-addressed name); `tide` has
no cloth. The fire caches are unchanged (the `hearth` tier-8 fire key is still a hit). Proof bakes, m3a.10 -> m3a.11 (the
same machine, measured 2026-11-29; `conjurer`'s m3a.11 bake beside a test run): `unveiling` 31 x 31, 151 frames, 30.2 -> 29.6 s, Newton 10,378 -> 10,986, CG 48,777 ->
39,193, halvings 1 -> 0, projected 176 -> 18; `conjurer` (implicit cloth-rigid group) 134 -> 201 s wall, 202 -> 299 s CPU (the
canopy's normal inertia now includes about 0.6 kg of air against the 1 and 1.2 kg props; inferred, not measured: the group's
sub-iterations converge more slowly; over the first 16 frames, the expensive part, m3a.10 84 s, `air_model normal` 83 s, `added_mass 0` 101 s,
`added_mass 0.2` 81 s; the group's rollbacks reset the cloth's counters, so no Newton totals); `hearth`'s pennant 33 s (below).
**cloth.shell m3a.12 (2026-11-29): every cloth key changes again**; cloth with added mass (the default air) gets new frames
(the added mass acts along each vertex's patch normal; [contract](SIMULATION_SOLVER_CONTRACT.md) Appendix C). The m3a.11
`conjurer` final failed (below); with m3a.12 it bakes, and `unveiling` and `hearth`'s pennant bake to new frames (not
re-rendered; measured finals beside other bakes: `unveiling` 157 s, Newton 12,332, 1 halving, none unconverged;
`hearth`'s pennant against the cached tier-8 fire, a cache hit, 58 s, Newton 14,922, no halving); `honey`, `cascade` (the
linear model) and `tide` are unaffected but for the key.
**cloth.shell m3a.13 (2026-12-02): every cloth key changes again**; only implicitly coupled sheets get new frames. Such a
sheet now continues from the binary32 state it offers at the end of every macro step, also when that time is an output
frame; m3a.12 did so only at macro ends that were not frames, so a coupled group's result depended on its frame rate (see
`cascade`'s slow motion; [contract](SIMULATION_SOLVER_CONTRACT.md) Appendix C). `honey`'s linen and `cascade`'s awning, and
their water, bake to new frames: **the `honey` and `cascade` bake numbers and renders below were made before this fix** and
have not been re-baked. `unveiling`, `conjurer` and `hearth`'s pennant compute what m3a.12 computed under the new key; `tide`
has no cloth.

Six scenes in `scenes/Showcase/Simulation/`, each with one idea, that together exercise every solver and every
coupling the engine has. Each section gives the idea, what it demonstrates, the design history (what was tried and
why it changed), the proof and the **measured final** bake and renders; the summary table is at the end.

**Where they live, and why not `FeatureBased/`.** `scenes/README.md` puts showcase scenes in `FeatureBased/`, but
`run_scenes.sh` renders every scene under `FeatureBased/` with a plain `render`, and these scenes need a bake first
(unbaked, their simulated meshes are empty and the fire medium is empty) and a fire render needs its EXR output
first. So they get their own folder, `scenes/Showcase/Simulation/`, driven by `scripts/simulation_showcase.sh`.

| Scene | Idea | Solvers | Coupling | Hero (final) |
|---|---|---|---|---|
| `unveiling` | silk drawn off a crystal orb | cloth | cloth with analytic colliders, a keyframed pin, self-collision | `rendered/showcase/unveiling/final/unveiling_denoised0085.png` (m3a.10 final) |
| `conjurer` | two props tossed up into a silk canopy | cloth + rigid | implicit cloth-rigid (analytic bodies with coupling surfaces), body-body contact | `rendered/showcase/conjurer/final/conjurer_denoised0022.png` |
| `tide` | a wave meets a tower of toy blocks | liquid + rigid | owned liquid-rigid, body-body stacking and collisions, a static solid, a drain | frame 20: `rendered/showcase/tide/final_1080_slowmo/tide_denoised0020.png` (an animation frame, 64 spp; the 512 spp hero `final/tide_denoised0010.png` is the same instant in the 121-frame bake) |
| `honey` | honey drizzled from a dipper onto stretched linen | viscous liquid + cloth | an inflow source; owned implicit sheet with viscosity | `rendered/showcase/honey/final/honey_denoised0070.png` |
| `cascade` | water poured along an awning's high edge runs down it as a film and spills into a basin with floats | liquid + cloth + rigid | one group: implicit sheet and owned bodies; box inflow source, surface tension and drain | frame 150: `rendered/showcase/cascade/final_1080_slowmo/cascade_denoised0150.png` (an animation frame, 64 spp) |
| `hearth` | a sooty pool fire held bright by a sustained pilot (real time, restaged 2026-11-28; the earlier slow-motion cut is `final_slowmo_16fps/`), a pennant riding its updraft above the flame | fire + cloth | one-way fire to cloth (aerodynamic drag) | `rendered/showcase/hearth/final/hearth_denoised0048.png` |

Every solver: cloth (`unveiling`, `conjurer`, `honey`, `cascade`, `hearth`), rigid (`conjurer`, `tide`, `cascade`),
liquid (`tide`, `honey`, `cascade`), fire (`hearth`). Every coupling: cloth-rigid (`conjurer`), liquid-rigid (`tide`),
liquid-cloth with viscosity (`honey`), liquid-cloth-rigid in one group (`cascade`), fire-to-cloth one way (`hearth`).

## How to bake and render

```sh
export RISE_SIMULATION_CACHE_DIR=/path/to/private/cache    # optional; default: the per-user cache folder
export RISE_BIN=/path/to/copy/of/rise RISE_SIM_BIN=/path/to/copy/of/rise_sim   # optional; default bin/
scripts/simulation_showcase.sh proof tide               # bake, then render the hero frame and the others
scripts/simulation_showcase.sh final tide bake          # bake only
scripts/simulation_showcase.sh final tide render        # the hero frame at final quality
scripts/simulation_showcase.sh final tide render animation   # every frame at 960 x 540, 64 spp, temporal_filter smooth (SHOWCASE_ANIM_WIDTH/HEIGHT/SAMPLES/TEMPORAL)
scripts/simulation_showcase.sh proof all
```

- **Proof and final values in one file.** A scene line written `<key> <final value>   # proof <proof value>` holds the
  final setting; `proof` mode writes a copy with the proof value substituted. Grid resolution, cloth vertex counts,
  the fire tier, film size, samples and the output folder are switched this way.
- **One copy per mode, baked and rendered from the same path:**
  `rendered/showcase/<scene>/<scene>.<mode>.RISEscene` (git-ignored). The default cache folder of a simulation is keyed
  by the scene file's path, so the bake and the render must read the same file.
- **What is baked:** every `simulation_group` and every producer that is no group's member (`awk` over the copy).
  Logs: `rendered/showcase/<scene>/<mode>/bake_<target>.log` (with `/usr/bin/time -l`), `status.txt`, and one
  `render_<frame>.log` per frame. Frames: `rendered/showcase/<scene>/<mode>/<scene>[_denoised]NNNN.png`.
- **Hero and other frames** come from each scene's header line `# showcase: hero <n> frames <a b c ...> [playback <fps>]`.
  The optional `playback <fps>` is the rate `animation` encodes the movie at; without it the movie plays in real time,
  (num_frames - 1) / (time_end - time_start) frames per second. `tide` and `cascade` sample 60 frames per simulated second
  and set `playback 30` (2x slow motion).
- **Animations are temporally stabilised** (2026-11-28): the animation copy gets `animation_options`
  `temporal_filter smooth` (a scene's own `temporal_filter` wins; `SHOWCASE_ANIM_TEMPORAL=none` turns it off) on top of
  the default fixed per-frame sample pattern. The cloth shimmer the owner saw in `unveiling` was OIDN's frame-to-frame
  residual, not the solver; more samples barely help (1024 spp: -12 %). Measurements, guidance and the motion-vector
  design: [RENDERING_INTEGRATORS.md](RENDERING_INTEGRATORS.md) §6.2 (draped silk 3.0 -> 1.4, background 0.45 -> 0.16).
  `rendered/showcase/movies/unveiling_stable.mp4` (960 x 540), `unveiling_1080.mp4`, before | after
  `unveiling_stable_vs_previous.mp4`. MP4s: `-c:v libx264 -pix_fmt yuv420p -crf 16 -preset slow -movflags +faststart`.
- Fire: never run two fire bakes at once (`rise_sim --gpu-lock` exists for that); the fire scene's primary output is
  a linear 32-bit EXR, with a PNG beside it.

## unveiling (cloth) — final

**Idea.** An unveiling. Crimson silk hangs from a brass rod just behind a black marble plinth and falls over the
crystal orb on it; after 1.8 s the rod rises and draws back, the silk's hem slides over the orb and lifts away.

**Demonstrates.** cloth.shell alone: a heavy silk satin (the built-in `silk-charmeuse`, 0.14 kg/m², since m3a.9;
the m3a.8 final below used the same mass and bending as overrides on silk-lightweight with `drag_coefficient 1.0`) in still
air (the m3a.9 default), gathered onto the rod (1.11 m on 1.0 m, so it hangs in folds), barrier contact with three analytic colliders
(the floor plane, the plinth box, the orb sphere), self-collision, friction, a pinned edge that follows a keyframed
scene object (`pin v0 follow rod`, the rod's `timeline`). Renderer: `weave_material` silk with thin transmission, a
dielectric orb with per-channel IOR (1.50 / 1.53 / 1.57: exaggerated dispersion), coated black marble, a brass collar.

**Art direction (round 2).** A small, bright key high on the left (0.12 m area light, so the path tracer finds the
orb's caustic and the orb takes a crisp highlight); a warm rim from behind and above through the silk (the folds'
edges and the translucency read); both kept out of frame; the camera aimed a little right so the plinth sits centred.
The hero is the moment the hem is halfway across the orb, chosen on the final bake (the finer mesh runs a few frames
later than the proof: 86 at proof, **85** at final).

**Proof.** 31 × 31 vertices (cloth-weight round): **30 s**, 0.18 GB, 1 step halving, none unconverged; the proof frames
listed are the round-2 ones (silk-lightweight, no air), not re-rendered. Frames `rendered/showcase/unveiling/proof/unveiling_denoised00{20,60,86,110,150}.png`.

**Final, m3a.8 (measured).** 61 × 61 vertices, 151 frames: **370 s** wall, **0.55 GB** RSS, 13 step halvings (the gathered
start), none unconverged, no warning. Hero 1920 × 1080, 512 spp: 5 min 49 s (349 s) →
`rendered/showcase/unveiling/final_m3a8/unveiling_denoised0085.png` (moved from `final/` on 2026-11-28). Animation 960 × 540, 64 spp, 151 frames: 30 min (1,823 s)
→ `rendered/showcase/unveiling/final_m3a8/anim/`, `rendered/showcase/movies/previous/unveiling_m3a8.mp4`. The first final (silk-lightweight,
no air, flat on the rod: 119 s) is kept in `rendered/showcase/unveiling/final_previous/` and
`rendered/showcase/movies/previous/unveiling.mp4`; why it changed: "Cloth weight and shimmer" below. Improve: the
orb's dispersion shows as colour in its body but the caustic on the plinth stays faint.

**m3a.9 final bake failed; fixed in the solver, m3a.10 (2026-11-28).** `silk-charmeuse` with the default air at 61 x 61,
the scene as committed: m3a.9 stopped after 101 s with "cloth Newton did not reach its tolerance (residual 10.197870
m/s^2)", 3 of 151 frames written (log: `rendered/showcase/unveiling/final_m3a9_failed_bake/`). Not the air: the same
scene fails with `drag_coefficient 0` (residual 1.35, in m3a.8 and m3a.9 alike), with m3a.8's air (C_d 1.0, rho 1.2)
under m3a.9's drag area (44), at 41 x 41 (0.063) and 51 x 51 (7.0), with 32 substeps (157) and with half the gather
(`stretch_u 0.95`, frame 9); m3a.8's final had passed by chance under its checkerboard drag area, already at 13 halvings.
The cause, from a per-iteration Newton trace: the fall onto the orb crumples the sheet into self-contact, and a cloth-cloth
pair whose points are only partly neighbours in the element pattern leaves an indefinite piece of its (projected,
positive definite) block in the pattern part that the multigrid is built on; the multigrid set-up then failed on the
projected Hessian itself, Newton was given no direction, fell back to scaled gradient steps and stalled (t = 0.085 s, h
down to 1.3e-4 s). m3a.10 solves that system by block-Jacobi CG on the whole matrix ([contract](SIMULATION_SOLVER_CONTRACT.md),
Appendix C); runs that never reach that case keep their frames (`conjurer`'s m3a.10 bake: all 91 silk and props frames
byte-identical to its m3a.9 cache). The scene is unchanged. Note that the gathered start (the whole sheet compressed 10 %
along u) stores about 4 J of membrane energy, ten times the drape's drop, so the silk crumples at up to 5.5 m/s in frames
1-6 before it unfurls over the orb; the m3a.8 final shows the same.

**Final, m3a.10 (measured, 2026-11-28).** 61 × 61, 151 frames: **753 s** wall (the first minutes beside another bake),
**0.57 GB** RSS, 16 step halvings (the crumple, frames 0-3), none unconverged, 102 block-Jacobi fallbacks, no warning; the
sheet stays outside the orb's 2 mm offset in every frame (nearest 0.1302 m from its centre, radius 0.128).
Hero frame 85 (the hem halfway across the orb, as before) 1920 × 1080, 512 spp: 10 min (600 s, machine shared) →
**`rendered/showcase/unveiling/final/unveiling_denoised0085.png`**. Animation 960 × 540, 64 spp, temporal filter smooth,
151 frames: 49 min (2,933 s, shared) → `rendered/showcase/unveiling/final/anim/`, `rendered/showcase/movies/unveiling.mp4`
(the m3a.8 movie is `movies/previous/unveiling_m3a8.mp4`). Contact sheet `movies/sheets/unveiling_m3a9.png` (every 9th
frame): the brief crumple onto the orb, the drape, the hem sliding off as the rod rises, the silk hanging in folds; nothing
exploded or passed through the orb.

## conjurer (cloth + rigid) — final

**Idea.** A conjurer's canopy. A square of champagne silk hangs by its four corners over a stage; a gilded cube and an
emerald ball are tossed up into it from either side, meet in the silk, punch it into peaks, are thrown back down by
it and bounce across the boards while the canopy billows. A warm spotlight pool, footlights, a cool rim, a dark red
curtain.

**Demonstrates.** cloth.shell and rigid.bodies in one implicitly coupled group (sub-iterated to a tolerance, step
halving on non-convergence): each prop is an **analytic** body (sphere, box: its own mass, plane contact and
**body-body contact**) whose coupling surface is its scene object's mesh (M9: `body ... surface <object>` with the
cloth's `collider_port <object>`), moved as a mesh collider of the cloth (`rigid_surface`); the cloth's contact
reaction is the bodies' load (`contact_reaction targets=ball,cube`). The silk is a heavy satin (`silk-charmeuse`,
0.14 kg/m², since m3a.9; the finals below: overrides and `drag_coefficient 1.0`) in still air (the m3a.9 default). Renderer: translucent silk weave, a metallic
gold GGX (Schlick, dark diffuse), coated emerald.

**Art direction (round 2).** The first final was too dark and read as a dark-blue shape on a dark-red backdrop
(`rendered/showcase/conjurer/final_v1/`, mesh bodies, no body-body contact). Now: champagne silk that separates from
the curtain, a visible warm spotlight pool from the front, stronger
footlights and a cool rim on the silk, larger props (ball 10.5 cm, cube 17 cm), the camera in so the canopy spans
about half the frame; the props tossed toward each other so they meet under the silk; a livelier stage (restitution
0.45). Hero: just after the props rebound, both in the air under the sagging silk (frame 22 on the final bake).
Round 3 ("Cloth weight and shimmer" below): the spot came from above the front through the canopy and skimmed the
silk, so its hard shadows drew stepped patches that flickered; it now comes from the front below the canopy (its pool
on the boards and the curtain base) and a soft box keys the silk.

**Design history.** (1) Before M9 a body on cloth had to be a mesh body without body-body contact (Engine requests,
1, now built). (2) A *free* silk dropped through which the props were tossed failed the cloth's Newton solve in five
attempts when it was pinched between a landing prop and the stage ("prescribed motion is infeasible ... pinched", then
"cloth Newton did not reach its tolerance" at t = 0.93-1.27 s); the canopy keeps the silk above the props.

**Proof.** Silk 31 × 31, 91 frames (cloth-weight round): **153 s**, 0.21 GB; no halving, none unconverged (the proof frames listed are
round 2's, not re-rendered). Frames
`rendered/showcase/conjurer/proof/conjurer_denoised00{08,11,18,24}.png`.

**Final (measured).** Silk 61 × 61 (was 49 × 49): **528 s** wall, **0.64 GB** RSS; no halving, none unconverged.
Hero 1920 × 1080, 512 spp, 6 min 31 s (391 s) → **`rendered/showcase/conjurer/final/conjurer_denoised0022.png`**;
animation 960 × 540, 64 spp, 91 frames, 21 min (1,256 s) → `rendered/showcase/conjurer/final/anim/`,
`rendered/showcase/movies/conjurer.mp4`. The round-2 final (silk-lightweight, no air, 49 × 49, the spot through the
canopy: 402 s) is kept in `rendered/showcase/conjurer/final_previous/` and `rendered/showcase/movies/previous/`.

**Final, m3a.9 (2026-11-28, `silk-charmeuse`, default air).** The same scene (61 x 61): **471 s** wall, **0.66 GB** RSS; the
silk `newton 30, cg 135, halvings 0, unconverged 0, projected 0`. Hero frame **22** unchanged, 1920 x 1080, 512 spp, 577 s
(the machine was shared) → `rendered/showcase/conjurer/final/conjurer_denoised0022.png` (practically the same picture as the
m3a.8 one; the canopy sags the same way). Animation 960 x 540, 64 spp, temporal filter smooth, 91 frames, 1,652 s →
`rendered/showcase/conjurer/final/anim/`, `movies/conjurer.mp4` (the m3a.8 movie is `movies/previous/conjurer.mp4`, the
round-1 one `previous/conjurer_v1.mp4`; the m3a.8 frames `rendered/showcase/conjurer/final_m3a8/`). Contact sheet
`movies/sheets/conjurer_m3a9.png`: the canopy rises as the props hit it, then settles into a steady sag; nothing exploded.
Flicker (`flick seq`, mean frame-to-frame change in 8-bit luma, frames 60-88, the curtain at left): 0.041 (m3a.8) -> 0.012.

**m3a.11 final failed; fixed in the solver, m3a.12 (2026-11-29, measured).** At the final settings the m3a.11 bake stopped:
`member silk at t = 0.266667: cloth contact: the kinematic stages did not reach the end of the step (400 stages)` (1,445 s on
a shared machine; reproduced, 1,135 s; the proof at 31 x 31 baked). Bisected over the first 12 frames at 61 x 61:
`added_mass 0` and `air_model normal` bake; lift and skin friction off (`lift_slope 0`, `skin_friction 0`) with the added
mass still fails (a pinch by the cube at 0.243 s); the added mass with its explicit configuration term switched off (a
diagnostic build) bakes, and so does the term taken at the step's start instead of BDF2's extrapolated state. Logged in
the failing run: the term's largest acceleration rose from about 1e4 m/s^2 when the props reached the canopy (0.18 s) to
1.8e6 m/s^2, and the fastest silk vertex from 4 to 23 m/s (the props move at about 4 m/s), until the silk sat 4e-7 m from
the cube's corner and the stages advanced 0.25% each. The term turned with each vertex's own normal, at the cell's rate
where the props dented the silk; m3a.12 turns it with the normal of the vertex's added-mass patch (Parsers README,
"Cloth that reads as fabric"). The candidates that did not hold: the plate's lift and friction Hessian (failing without
them), the added mass's inertia alone (bakes without the term), and the coupling's accounting (the reaction offered to the
props is the barrier's force on the cloth, whatever the cloth's inertia: consistent by construction). **Final, m3a.12:**
61 x 61, 91 frames, all sealed, **1,272 s** wall (the first minutes beside two other bakes and a test suite), 0.67 GB RSS;
the silk's last progress `newton 30, cg 120, halvings 0, unconverged 0, projected 0` (the group's rollbacks reset these
counters, so they are not totals); the fastest silk vertex 4.5 m/s (frame 6). Not re-rendered.

## tide (liquid + rigid) — final

**Idea.** A child's tower of painted wooden blocks stands on the dry sand floor of a glass aquarium; a dam of green
water is released behind it with a toy boat riding on top. The wave lifts the blocks off one another, the tower comes
apart, and blocks and boat float, roll and knock together while the water runs up a sand beach and sloshes back.

**Demonstrates.** rigid.bodies (six stacked bodies of three shapes plus the boat: body-body contact and stacking, the
tank and the beach as planes) and liquid.mac in one group: the liquid owns the exchange and solves the bodies' six
degrees of freedom in its pressure solve (buoyancy, the wave's push, wakes); rigid.bodies owns every contact and gives
the liquid's copies the same contact (`body_contact`). A static `solid plane` (the beach) and an M9 `drain` (the open
rim). Renderer: tinted water, 6 mm glass panes (both dielectrics now specular: `scattering 1e6`, which removed the
soft, defocused look of the proof), a lightbox backdrop, a softbox for caustics.

**Art direction (round 2).** The camera pulled back to show the whole tank, the palette cut to natural wood, red and
one blue, a darker room around a lightbox; hero: the instant the wave face meets the still-standing tower.

**Design history (the ceiling).**

| Version | Tank / water | Result |
|---|---|---|
| round 1 | 0.6 m tall, dam 0.245 m, vertical far wall | proof: run-up to about 0.53 m |
| final 1 | the same at 128 cells | **3,575 s, 3.0 GB, no warning, but a thin sheet climbed the far corner to the ceiling and spread along it**: rejected |
| `top open` (proof) | 0.6 m, dam 0.22 m, top an open boundary | **29.6 million clamped faces** in 2,805 steps and ten times the bake time: rejected |
| final 2 | 0.7 m tall, dam 0.21 m | 3,583 s, 4.8 GB, no warning; the corner film still reached the 0.7 m ceiling at 128 cells: rejected |
| final 3 | 0.7 m, dam 0.21 m, a sand beach (31° slope to 0.12 m at the far wall) | 4,618 s, 5.0 GB, 2 faces clamped; the film still reached the ceiling: rejected |
| **final 4** | 0.7 m, dam 0.18 m (wider), the beach, and a **drain along the rim** (top 2 cm: an open tank's spill) | below |

The corner film is thin (a few cells) and appears only at 128 cells; it reads as a numerical wall jet rather than a
physical run-up (a 0.2 m bore runs up a vertical wall by a few times its height, not 0.7 m). Worth a look by the
liquid owner: free-slip corners at high resolution.

**Proof (final 4's design).** 64 cells: **419 s**, 0.68 GB, no clamped faces; the rim drain removed 0.059 L. Frames
`rendered/showcase/tide/proof/tide_denoised00{08,14,22,30,90}.png`.

**Final (measured, final 4).** 128 cells (6.25 mm), 121 frames: **3,106 s** (52 min) wall, **4.97 GB** RSS; no clamped
faces, no warning; the rim drain removed 0.21 L of corner film over the run (1% of the 20.45 L), so nothing collects
on the ceiling; a few drops of that film fall back from the rim later. With the lower dam the wave lifts the tower's
lower blocks and topples the ball, and the stack drifts off afloat rather than bursting apart. Hero (the wave face
meeting the standing tower) 1920 × 1080, 512 spp → **`rendered/showcase/tide/final/tide_denoised0010.png`**;
animation 960 × 540, 64 spp → `rendered/showcase/tide/final/anim/`. Render times: hero 12 min (732 s), animation 47 min (2,815 s).

**Re-rendered 2026-11-28 (no re-bake).** `tide` has no cloth: the cache of the final above reports `complete` under the m3a.9
binaries, so only the renders were redone, with the frame default of fixed sample patterns and the temporal filter (cache
read from the previous round's scratch folder). Hero frame 10 unchanged, 656 s; animation 3,399 s (shared machine) →
`rendered/showcase/tide/final/`, `movies/tide.mp4` (before: `movies/previous/tide.mp4`, frames `tide/final_m3a8/`); sheet
`movies/sheets/tide_m3a9.png`. Flicker, frames 90-115 over the still backdrop at the left and top: 0.235 -> 0.090.

**Slow motion (2026-11-30).** A 0.8 m tank is tabletop scale, and at that size the water sloshes too fast to read in real
time, so the scene is now shown at half speed: the same 4 s of simulated time is sampled at 60 frames per simulated
second (241 frames) and played at 30 fps, an 8 s clip. The scene changes: `num_frames 241` (`time_start 0`, `time_end 4`
unchanged), `frames 241` **and `frame_rate 60`** on both simulations (the rate defaults to 30, so without it 241 frames
would span 8 s of simulated time), and the rigid `substeps` 16 -> 8, which keeps its step at 1/480 s; the header's hero
frame and stills (10 and 0 20 40 110) become 20 and 0 40 80 220, the same instants. The step lengths did not all stay the
same: the scene wrote no `macro_step`, so the group's coupling step was the frame interval and **halved** with it (1/30 ->
1/60 s): the liquid and the blocks exchange loads and states twice as often, a finer-coupled bake rather than the old run
sampled more finely (the scene now writes `macro_step 0.016666666666666666`, the value it already had: `rise_sim status`
gives the same keys and still reports the 241-frame cache complete). Frame 2k of the new bake is not the state
of frame k of the old one (in a 64-cell proof pair only a handful of frames have equal content-addressed names), though
the sequence of events is the same in stills at the same instants (64 and 128 cells; the blocks' small positions differ,
as two bakes of a chaotic splash do). Bake (128 cells, 8 threads, shared machine): **2,502 s** wall, **1.52 GB**
RSS, 4,535 liquid steps (old: 4,283), no clamped faces, no warning; the rim drain removed **1.05 L** (old: 0.21 L; 5% of
the 20.66 L). The drain runs at every liquid step whatever the frame rate, so the difference is not the sampling: it comes
with the changed coupled trajectory (more of the corner film and spray reaching the rim); the cause was not isolated. Animation: 241
frames at 1920 x 1080, 64 spp, `temporal_filter smooth` (the method of the 1080p `tide_1080.mp4`), 30,488 s (8 h 28 min) on a heavily shared machine, 1.06 GB RSS, every frame read from the cache,
`rendered/showcase/tide/final_1080_slowmo/`, encoded at 30 fps to `rendered/showcase/movies/tide_1080_slowmo.mp4`
(by hand: `scripts/simulation_showcase.sh ... animation` then encoded at the sampling rate, 60 fps; it now honours the
header's `playback 30`).

## honey (viscous liquid + cloth) — a real pour (M9)

**Idea.** Honey drizzled from a wooden dipper onto a linen napkin stretched in a square walnut frame: the rope thins
as it falls 26 cm, piles into a glowing amber mound that slumps and spreads, and the linen sags under it. Low warm
light from behind and above, so the honey glows.

**Demonstrates.** An M9 inflow source (`source pour cylinder ... speed 0.25 schedule 0 0 0.15 1 2.6 1 3.2 0`: a nozzle
1.4 cm in radius, ramped in over 0.15 s, held, tapered off by 3.2 s) on liquid.mac with viscosity (10 Pa s,
1420 kg/m³) and an implicitly coupled linen sheet (no-slip wall of the viscous solve; the drag reaches the cloth).
Renderer: honey as a strongly absorbing dielectric (1 cm passes 0.93 / 0.62 / 0.22, IOR 1.49), woven linen, walnut.

**Limits designed around.** The nozzle is 4 cells across its radius at the final 128 cells (2 at the proof's 64,
where the rope's tip erodes: M9's stated limit), emits into air, and sits more than two cells from the sheet; no
coiling is expected at these resolutions (M9 saw none). Linen pinned all round, 0.5 kg/m².

**Proof.** 64 cells, linen 17 × 17, 151 frames: **623 s**, 0.89 GB; rotation stretch up to 0.044%, linearisation
0.035% (no warning), barrier holes 0, source added 0.449 L. Frames
`rendered/showcase/honey/proof/honey_denoised00{15,30,45,75}.png`, `..._0150.png`; hero frame 45 (the rope landing on
its growing mound). The first version (a pillar released at t = 0) is described in the previous round's history: it
read as a bell, not a pour.

**Final (measured).** The first final, 128 cells with the 0.5 kg/m² linen, baked in 14,732 s (4.1 h, 2.0 GB) and its
progress detail **warned**: linearisation correction up to 1.8% (rotation stretch 0.73%), where the rope lands on
the linen; not shipped. The committed final: **96 cells** (4.7 mm; the nozzle 3 cells in radius, at M9's stated
floor) and the linen at **1.0 kg/m²**: **2,982 s** (50 min) wall, **1.16 GB** RSS; rotation stretch up to 0.18%,
linearisation correction up to 0.18% (no warning), barrier holes 0, no clamped faces; the source added 0.4497 L, the
liquid within 0.0001 L of its target. Hero (the rope landing on its spreading pool) 1920 × 1080, 512 spp →
**`rendered/showcase/honey/final/honey_denoised0070.png`**; animation 960 × 540, 64 spp, 151 frames →
`rendered/showcase/honey/final/anim/`. Render times: hero 6 min 5 s (365 s), animation 36 min (2,177 s) (these are the m3a.8 numbers; the m3a.9 re-bake is below). **m3a.9 re-bake (2026-11-28, linen in default air, same scene):** **3,174 s** (53 min) wall, **1.17 GB** RSS; 4,801 steps; rotation stretch up to
0.15%, linearisation correction up to 0.16% (no warning), linen no halving, none unconverged, barrier holes 0, no clamped
faces; source added 0.4497 L, liquid volume 0.4547 L. Hero frame 70 unchanged (480 s; practically identical to the m3a.8
one), animation 2,724 s, flicker (frames 100-130, backdrop at upper left) 0.100 -> 0.030; movie `movies/honey.mp4`, before
`movies/previous/honey.mp4`, m3a.8 frames `rendered/showcase/honey/final_m3a8/`, sheet `movies/sheets/honey_m3a9.png`
(the pour, the pool, the taper-off read as before). Improve: no coiling (needs a rope several cells across
where it buckles: a finer grid than a warning-free bake allowed here); the pool's rim is smooth at 96 cells.

## cascade (liquid + cloth + rigid, one group) — a pour at 192 cells

Named `monsoon` and staged as rain until 2026-11-30; the rain rounds below are that staging, and their frames and
movies keep the old name (`rendered/showcase/monsoon/`, `movies/monsoon*.mp4`).

**Idea.** Water sluiced onto a striped awning held in a frame tilted over a raised stone basin. A narrow sheet of
water is poured along the awning's high edge and runs down the cloth as a thin film; the awning bellies under the
weight and the water spills over its low edge in a wide curtain that breaks into filaments, into the basin, where two
wooden floats, a painted ball and a toy boat rock in the waves and knock together.

**Demonstrates.** All three non-fire solvers in **one** `simulation_group` (`courtyard`): liquid.mac owns both
exchanges, the awning is an implicitly coupled sheet and the floats are rigid.bodies bodies in the same pressure
system; rigid.bodies owns their contact. The inflow is a box `source` (`source pour box -0.340 0.5274 0.0 0.03 0.014
0.38 ... speed 0.75`, 3 cm wide and 1.4 cm thick across the high edge, tilted with the awning, for 2.6 s), the water
has its real density and surface tension (`density 1000`, `surface_tension 0.072`), and an overflow `drain` in a
corner keeps the basin below its kerb. Renderer: a striped `weave_material` driven by an `expression_painter` on the
cloth's UVs, tinted water, coated tiles.

**Why a pour and not rain (2026-11-30).** With no wetting model a drop that lands on the cloth stays a bead: at 64,
128 and 192 cells the rain read as glass beads on the awning for the first half of the shot (a drop under 2 cells in
radius evaporates, so the smallest drop is 2.8 cm across at 64, 1.4 cm at 128 and 0.95 cm at 192). Surface tension
rounds the spill; bake times with and without it were within run-to-run variation on a shared machine (not separately
profiled). Viscosity added 55% to the bake for no visible gain and is not used.
A source refills its box every step, so a wide or slow one leaves a standing slab on the cloth; the narrow, fast
strip gives a film with the stripes showing through, and the small lip at the high edge is gone by 3.0 s (frame 180 of
the 241-frame scene).

**Final (measured, 192 cells, 4.7 mm), 121 frames at 30 per s.** The committed scene's bake: **7,142 s** wall, **3.59 GB**
RSS, 5,648 steps; sheet rotation stretch up to 0.028% (the rain at 128 read 0.95%), 4 clamped faces, no warning, no water
through the cloth; the drain removed 4.10 L, liquid volume 69.8 L. (A first scratch bake of the pour, on a heavily loaded
machine, took 99 min wall and about 5 GB RSS.) The proof setting is 128 cells.

**Slow motion (2026-12-01).** As for `tide`, the same 4 s of simulated time is sampled at 60 frames per simulated second
(241 frames) and played at 30 fps, an 8 s clip at half speed, so the spill and the floats can be followed. The scene
changes: `num_frames 241` (`time_start 0`, `time_end 4` unchanged), `frames 241` **and `frame_rate 60`** on all three
simulations (the rate defaults to 30), the rigid `substeps` 16 -> 8 and the cloth's default 8 written as `substeps 4`,
which keep their steps at 1/480 s and 1/240 s; the liquid has no substep setting. The group's `macro_step` (1/240 s),
the pour's `start`/`end` (seconds) and every physical setting are unchanged; the header's hero frame and stills (75 and
15 30 45 110) become 150 and 30 60 90 220, the same instants. Even with the macro step unchanged this was a re-bake, not
a resampling: frame 2k of the new bake is not the state of frame k of the old one (only 6 of the water's 246 cache entry
names are shared between the old and new bake, at 128 cells and again at 192), though the sequence of events is the same
in stills at the same instants, with the floats in different places as two bakes of a chaotic splash differ. The cause
was the cloth (cloth.shell m3a.12): at the end of a macro step an implicitly coupled sheet went on from the binary32 state
it offers to the liquid's linear copy, except when that time was an output frame, where it went on unrounded, so which
macro ends were frames changed the run. Fixed in m3a.13 (2026-12-02): the sheet rounds at every macro end, and a coupled
liquid + cloth group at a fixed macro step now gives the same bytes at 30 and 60 frames per second
(`LiquidClothCouplingTest` O; `LiquidRigidTest` F shows that the liquid with owned rigid bodies already did; on the
first 0.23 s of this scene's proof, 8 frames at 30 and 16 at 60 frames per second, every 30-fps cache entry of the water,
the awning and the floats is also in the 60-fps cache, against 1 or 2 per member before the fix). The numbers in this
section were measured before the fix. Bake (192 cells, the solvers' default thread counts, as the scene
no longer pins them: `liquid.mac` uses min(16, hardware threads), 16 on the 16-core machine; shared machine): **4,183 s**
wall, **3.28 GB** RSS, 5,656 steps, 1 clamped face, sheet rotation stretch up to 0.028%, linearisation correction up to
0.011%, barrier holes 0, no warning; the pour added 24.27 L, the drain removed **4.61 L**, liquid volume 69.30 L (target
69.30 L); the 121-frame bake's figures are in "Final" above. Proof (128/21 x 18
cells): 1,086 s, 3,425 steps (old proof: 3,394), no clamped faces, rotation stretch 0.01%. Animation: 241 frames at
1920 x 1080, 64 spp, `temporal_filter smooth` (the method of `cascade_1080.mp4`), 34,445 s (9 h 34 min) on a shared machine
(old, 121 frames: 17,368 s), 1.82 GB RSS, every frame read from the cache, `rendered/showcase/cascade/final_1080_slowmo/`,
encoded by hand at 30 fps to `rendered/showcase/movies/cascade_1080_slowmo.mp4`.

**Rain (round 2).** The first rain (the same drops released 5 cm above the awning's high edge, so up to 17 cm above
its low end, at 1.2 m/s) kicked the awning to a rotation stretch of 2.2% (warning). Tilting the release box with the
awning and slowing the drops to 0.5 m/s: 0.45% / 0.14%, no warning. The M9 barrier-hole fix reads 0 holes.

**Limits designed around (and how the design got there).** The awning is pinned on all four edges (no free edge at
a waterline). The progress detail flagged the rotation stretch above 1% in four of the six attempts; what changed it:

| Attempt | Awning | Rain | Rotation stretch / linearisation | Outcome |
|---|---|---|---|---|
| 1 | cotton 0.5 kg/m², taut, tilt 0.22 | slab 7 cm above | 1.6% / 1.5% (warnings) | no belly: the water ran off as a film thinner than 2.5 cells |
| 2 | cotton 0.8, cut 13% full (`stretch 0.87`) | larger slab | **60% / 1,800%** | the slack sheet buckles: never start a pinned sheet compressed |
| 3 | polyester-knit 0.8 (100-150 N/m), tilt 0.15, macro step 1/240 | | 2.6% / 1.0% | a deep bag that held all the water: no spill |
| 4 | knit stiffened to 600/500 N/m, 1.2 kg/m², tilt 0.25 | | 1.2% / 0.53% | bag, spill and floats as designed |
| 5 | as 4, macro step 1/480 | | 1.3% / 0.57% | the liquid's own CFL steps already ruled: no gain |
| 6 | as 4, 2.0 kg/m² | | 1.4% / 0.78% | weight alone does not help |
| 7 | as 6 | three boxes stepped 2-6 cm above the tilted awning (the impact was the kick) | 0.79% / 0.39% | proof round 1 |
| 8 | as 6 | M9 drops, 5 cm above the high edge, 1.2 m/s | 2.2% / 0.67% | warning |
| **9** | as 6 | **M9 drops in a box tilted with the awning, 3.5 cm above it, 0.5 m/s** | **0.45% / 0.14%** | committed |

**Proof (rain).** 64 cells along x (1.4 cm), awning 21 × 18, 121 frames, macro step 1/240 s: **179 s**, 1.09 GB;
rotation stretch 0.45%, linearisation 0.14%, barrier holes 0 (20 faces not judged), rain added 21.6 L, drain removed
2.7 L. Frames `rendered/showcase/monsoon/proof/monsoon_denoised00{15,30,45,75}.png`, `..._0110.png`; hero 75 (the
spill over the low edge with the rain still falling and a crater where it lands).

**Rain final (measured).** 128 cells (7 mm), awning 41 × 35, 121 frames: **3,247 s** (54 min) wall, **2.75 GB** RSS;
rotation stretch up to 0.44%, linearisation correction up to 0.18% (no warning), barrier holes 0 (5 faces not
judged), no clamped faces; rain added 21.61 L, the drain removed 2.92 L, liquid volume within 0.01 L of its target.
Hero 1920 × 1080, 512 spp, 9 min 29 s → **`rendered/showcase/monsoon/final/monsoon_denoised0075.png`**; animation
960 × 540, 64 spp, 121 frames, 42 min → `rendered/showcase/monsoon/final/anim/` (m3a.8 numbers; the m3a.9 re-bake is below).
**m3a.9 re-bake (2026-11-28, awning in default air, same scene):** **1,577 s** (26 min; the machine was less busy) wall,
**2.54 GB** RSS; 3,386 steps; awning no halving, none unconverged; sheet rotation stretch up to **0.95%** (was 0.44%: under
the 1% warning threshold but close; a note for the cloth/liquid owners), linearisation correction up to 0.45%, barrier
holes 0 (5 faces not judged), no clamped faces; rain added 21.61 L, drain removed 2.764 L, liquid volume 68.24 L (target
68.24 L). Hero frame 75 unchanged (493 s): the same spill; the awning is a little steeper-edged and the floats sit
differently. Animation 2,046 s; flicker (frames 90-115, whole frame) 6.44 -> 5.76, the still backdrop 0.154; movie
`movies/monsoon.mp4`, before `movies/previous/monsoon.mp4`, m3a.8 frames `rendered/showcase/monsoon/final_m3a8/`, sheet
`movies/sheets/monsoon_m3a9.png`. Improve: the ground and sky are
still plain (an environment map or a courtyard set would finish it).

## hearth (fire + cloth) — final

**Idea.** A fire-lit still life (real time since 2026-11-28; slow motion before). A pool fire burns in a ring of firebrick on a slate floor and is the
room's only key light: a yellow-orange flame on a blue base, puffing, under a dark smoke column. A saffron silk
pennant, pinned along its lower edge to an iron rod 1.55 m up and standing in the plume's jet above the flame, is
tossed by the updraft; a heavy glass tumbler of water on a low oak stool catches the flame; the only other light is a weak warm
bounce from the floor in front of the hearth (look 2, 2026-11-29; look 1 had a cool moon and window light).

**Demonstrates.** fire.methane version 4 (the certified 0.30 m / 33 kW burner, tier 6 proof / tier 8 final, fast mode)
with the owner's chosen soot look (`methane_soot_yield 0.1`, `soot_radiative_fraction_cap 0.45`,
`soot_self_absorption 1`; docs/SIMULATION_FIRE_LOOK.md variant C), and a **one-way fire-to-cloth coupling**: the
pennant's gas comes from the fire's cache (since cloth.shell m3a.11 through `gas_sample` into `surface_air`: velocity,
temperature, ideal-gas density at its vertices, the cloth's own plate air model making the load; the rendered final is
still the m3a.10 bake, whose `surface_load` came through `aerodynamic_drag`, quadratic drag on the velocity relative to
the cloth). The fire does not heat, scorch or burn
the cloth, and the water is static geometry. Renderer: the spectral path tracer (the blue base is the CH*/C2*/CO2*
chemiluminescence, which only the spectral integrator evaluates; soot glows in either), the emitting medium as the
key light on silk, glass, stool and floor.

**Honesty.** Yield 0.1 is a sooty-fuel look on methane chemistry: about three times methane's fitted soot, and real
methane lets almost none escape (the smoke column is not methane's; the yellow flame is). The tall, bright, puffing flame is the certified burner's
**ignition-pilot phase**, fire time 1.0-2.06 s; at about 2.1 s the pilot ends and the flame settles to 0.4-0.5 m, 8-16
times dimmer (SIMULATION_FIRE_LOOK.md, second section). Since 2026-11-28 the scene holds the pilot on (`pilot_duration 16`) and
shoots fire time 2.5-6.5 s: the pilot is a non-physical heat input of about 15 kW, half the fire's own, recorded as
`SYNTHETIC_NON_PREDICTIVE` in the case (SIMULATION_FIRE_LOOK.md "Sustained pilot"). It keeps the bright pilot-phase
flame, not the start-up's tallest tongues.

**Timing (before 2026-11-28): a slow-motion shot inside the pilot phase.** The fire's frames are a fixed 1/16 s apart and play back at
scene time = fire time (the cache's time map has scale 1; no option changes it, and the frame cadence is fixed), so a
"higher cache frame rate" is not available. The shot therefore renders scene t = 0-1.05 s (fire time 1.0-2.05 s) as
64 frames, 1/60 s apart, meant to be played at 16 fps: a quarter-speed slow motion, 4 s on screen. Between fire frames
the renderer holds the earlier frame advanced by its velocity, so the in-between frames move rather than repeat (they
are not new solver states). The pennant is baked at 60 Hz, so every rendered frame has its own cloth state. Exposure:
the PNG at +8 EV through ACES from the linear EXR (the flame's 99.9th-percentile pixel is 0.1-0.36 linear; +8 keeps the
set readable, ACES rolls the flame core off); the EXR is the primary output.

**Design history.**

| Step | Change | Why |
|---|---|---|
| round 1 | soot-free version-3 fire, window 1.0-4.5 s, hero at 3.5 s | the fire was reserved; look development on a partial cache showed a tall uniform blue column (the version-3 placeholder chemistry term) |
| round 2 | soot look C, window 1.0-2.07 s, slow motion, exposure +8 EV | the owner's choice; only the pilot phase is tall and lively |
| pennant 1 | hanging from a rod beside the plume, then over the plume's axis | **limp**: a pennant hanging edge-on in an updraft feels only the tangential drag (coefficient 0.02); no flutter |
| pennant 2 | laid out level over the plume from a rod behind the fire, 1.45 m up, silk-lightweight (70 g/m²) | the updraft meets its face, but at 1.45 m the hot, thin gas only about balanced its weight: it drooped |
| pennant 3 | silk chiffon (25 g/m²), 0.46 × 0.58 m, the rod 1.22 m up, saffron colours | proof: lifted and tossed by the puffs, lit warm by the flame below |
| **pennant 4** | the rod raised to 1.42 m | the tier-8 pilot flame is taller than tier 6's (to about 1.4 m in the biggest puffs): at 1.22 m it licked the silk, which nothing in the model burns |
| **round 3** (2026-11-28) | `pilot_duration 16`, window 2.5-6.5 s, real time: 96 frames 1/24 s apart (`time_end` 3.958), pennant 241 frames at 60 Hz, `time_offset` 2.5; showcase frames hero 48, 12 36 60 84 | the owner wants the tall flame sustained; the sustained pilot holds the bright flame through 6 s; the pennant, laid out for the start-up plume, was folded over the rod by about 1.5 s and from about 2 s of the shot hung limp below it (resolved by the next row) |
| **pennant 5** (2026-11-28) | a 0.30 x 0.58 m strip, 30 g/m², pinned along its lower edge to a rod 1.15 m up directly over the plume axis (x = y = 1.04), standing up and leaning 30 degrees towards the camera | the sustained plume is a narrow jet (about 4 m/s on the axis, 0.25 m wide, 2-6 m/s with the puffs) that lifts a level sheet 5-25 times its weight: the sheet is thrown over a rod beside the jet (1.36 m from the axis) and then hangs limp outside it, at every density from 25 to 70 g/m² and every rod height from 1.0 to 1.42 m tried. A light strip pinned inside the jet stays up (free edge 1.38-1.70 m, never below the rod, 0.17 m or more clear of the 1000 K gas), leaning either way with the puffs and flicking its tip |
| **pennant 6** (2026-11-28) | tier-8 fire; a 0.38 x 0.58 m strip, **15 g/m^2**, pinned to a rod **1.55 m** up over the axis, leaning 30 degrees; `substeps 16`, `newton_iterations 100`; camera pulled back and up (`location` 2.12 -1.48 0.40, `lookat` z 1.06, `fov` 50), the rim spot moved up 0.40 m with it, the wall raised to 9 m | at tier 8 the gas above 1000 K reaches 1.39 m (fire time 3.0 s) and the rod at 1.15 m sat in it; the 17 x 31 bake of the 0.30 m, 30 g/m^2 strip stopped at 2.117 s (residual 64 m/s^2). Scratch tests: self-collision off converged, 16 substeps converged, 100 Newton iterations alone failed (16.6); the coordinator's diagnosis: with self-collision on, some self-contact pairs made the multigrid preconditioner set-up fail and the solver fell back to gradient steps, fixed in cloth.shell m3a.10 (block-Jacobi CG fallback): the original 17 x 31 strip then bakes with default settings (88 s, 2376 fallbacks, none unconverged). A rod 0.14 m above the flame holds the silk clear and the jet there (4 m/s, 0.16 m half-width) keeps it up. Tried (bake 36-72 s each, all 241 frames): rod 1.50 m (failed at 2.18 s, residual 0.002), 1.55 m, 1.60 m; widths 0.30, 0.34, 0.38 m; 15, 20, 30, 36, 40 g/m^2 (the heavier the strip, the more it crumples: centreline chord/arc 0.77 at 40 g/m^2, 0.85 at 30, 0.91 at 15) |

**Proof.** Tier 6 fire, window to 2.07 s, 18 frames: **954 s** (16 min), 1.45 GB RSS; pennant 13 × 25 at 60 Hz: 3 s.
Frames `rendered/showcase/hearth/proof/hearth_denoised00{20,28,44,63}.png` (EXR beside each; pennant 3, rod at 1.22 m).
**Proof, round 3 (2026-11-28; sustained pilot, window to 6.5 s).** Tier 6 fire, 65 frames from 2.5 s: **2,925 s**
(49 min) of Metal, 3962 steps, no retries, 1.41 GB RSS; pilot 15.4 kW = 48% of the fire's 31.9 kW at the end; pennant
13 × 25 at 60 Hz, 241 frames: 16 s, no halving, none unconverged, 470 projected steps. Frames (640 × 360, 32 spp,
13 s each) `rendered/showcase/hearth/proof/hearth_denoised00{12,36,48,60,84}.png` and the strip
`hearth_sustained_proof_sheet.png`: a bright yellow flame with a blue rim in every frame. With pennant 5 (the cloth alone re-baked against the cached fire: 9 × 17, 16 s, 0.24 GB) the same frames are re-rendered and the strip is
`hearth_pennant_proof_sheet.png` (`hearth_sustained_proof_sheet.png` keeps the earlier pennant); the pennant stands over the rod in every frame.
**Look pass (2026-11-28).** At pennant 5 the strip was small, dim and lost against the dark wall. Changes (no fire or cloth
change): the camera aims higher and is slightly tighter (`lookat` z 0.90, `fov` 48: the ring and the pennant's 1.70 m free
edge both stay in frame), the silk painters are brighter (warp 0.95 0.55 0.15, weft 1.0 0.80 0.40), the plaster is a little darker
(0.36 0.31 0.26), and a faint cool `spot_light` (`pennant_rim`, power 0.0065, between the wall and the pennant, aimed back at it)
back-lights the silk; it reads in frames 12 36 48 60 84 with the flame still the dominant light. Tried and dropped: a
narrow cone (4 deg inner, power 0.0045: pennant dim again) and a hard 20 deg cone (a visible disc of haze round the pennant).
**Tier-8 sustained fire bake (final settings, window 2.5-6.5 s, 65 frames):** 5,688 s (95 min) of Metal, 4052 steps,
2.94 GB RSS, no retries, no solver warnings, pilot 10.3 kW = 33% of 30.7 kW at the end. The tier-8 flame is taller than tier 6's
(gas above 1000 K up to 1.39 m at fire time 3.0 s, median 0.93 m; SIMULATION_FIRE_LOOK.md "Sustained pilot"), which is why the pennant moved up.
**Final (2026-11-28, real time, measured).** Fire tier 8, fast mode, `pilot_duration 16`, window 2.5-6.5 s (the bake above, a cache hit:
key `33c865aaf9a0` unchanged); pennant 19 x 31 (589 vertices) at 60 Hz, 241 frames, rebaked against the cached fire in **54 s**, 0.59 GB (cloth.shell m3a.10; the m3a.9 bake of the same scene has byte-identical frames), Newton
12,710 iterations, no halving, none unconverged, no projected steps, no block-Jacobi fallbacks. **Clearance** (the cloth's vertices against the cell boxes of the cached
fire's gas above 1000 K, for each of the 96 rendered frames and the fire frames either side of it): **minimum 0.142 m, mean 0.493 m**; the minimum is the
rod line against the 1.39 m puff at 0.5 s of the shot. The strip stands the whole shot: 59-88 degrees above horizontal seen from its rod (mean 80), free edge 1.95-2.10 m,
highest vertex 2.12 m, nothing below the rod, free-edge sway 0.3 m. Hero (frame 48) and frames 12 36 60 84, 1920 x 1080, spectral, 256 spp, 16 wavelengths, OIDN: 16 min 4 s for frame 48 (14.5-25 min for the others, on a shared machine) -> **`rendered/showcase/hearth/final/hearth_denoised0048.png`** (and `.exr`; `hearth_denoised00{12,36,60,84}.png`);
animation 1920 x 1080, 16 spp (the same samples per frame as the 960 x 540, 64 spp animations), 96 frames, `temporal_filter smooth`, fixed sample pattern: 1 h 38 min -> `rendered/showcase/hearth/final/anim/` and
**`rendered/showcase/movies/hearth_1080.mp4`** (24 fps, 4 s, the encoding above); contact sheet `rendered/showcase/hearth/final/hearth_contact_sheet.png`.
**A0: the held explicit traction (2026-11-29, m3a.10, measured).** The scoping plan suspected part of the pennant's toss was
an artefact of `aerodynamic_drag`'s traction held over each 1/60 s macro step (relaxation rate rho C_n |w| / (2 m'') per
second). The pennant was re-baked against the cached tier-8 fire with the macro step split by 2 and 4 (120 and 240 Hz
outputs, 8 and 4 substeps: the same substep, the traction re-evaluated 2 and 4 times as often) and compared over
t >= 0.5 s at 60 Hz (free-edge mean): edge height range 0.118 / 0.187 / 0.145 m (1/60, 1/120, 1/240 s holds), lean
68-89 / 62-90 / 65-89 degrees (mean 80, 80, 81), high-passed sway (1 s window) 0.096 / 0.095 / 0.089 m rms, share of the
height's variance above 3 Hz 0.32 / 0.20 / 0.36, above 8 Hz 0.028 / 0.006 / 0.015 (3.8 / 3.3 / 3.6 mm rms). The spread is
that of a chaotic run under a small change, with no trend in the macro step: the held traction is not a material
artefact for this aligned pennant (its normal relative speed is small); at most a few millimetres of the content above
8 Hz. The 16 Hz sample-and-hold of the fire's frames remains (milestone M2).
**cloth.shell m3a.11 pennant (2026-11-29; re-baked against the cached fire, not re-rendered).** The scene now feeds the gas
(`port_source surface_air from fire.volume via gas_sample time_offset 2.5`, no `drag_coefficient 0`), so the pennant has the
plate model's lift, skin friction and added mass in the plume's gas. Bake: 241 frames, **33 s**, 0.59 GB, Newton 11,831
iterations (m3a.10: 12,710), CG 58,778 (103,331), no halving, none unconverged, one projected step; the fire a cache hit.
Measured (t >= 0.5 s, free-edge mean, m3a.10 first): edge height 1.985-2.103 m -> 1.938-2.111 m (range 0.118 -> 0.174 m);
lean above horizontal 68-89 -> 63-89 degrees (mean 80 -> 81); high-passed sway 0.096 -> 0.095 m rms, lateral range
0.13 x 0.36 -> 0.14 x 0.41 m; share above 3 Hz: height 0.32 -> 0.53 (13 -> 26 mm rms), across 0.09 -> 0.18, along the
rod 0.13 -> 0.06 (34 -> 22 mm rms); above 8 Hz 3.8 -> 4.0 mm rms; clearance to gas above 1000 K at least 0.142 m (the rod;
unchanged), highest vertex 2.12 m. Without the added mass (`added_mass 0`) the lift holds the strip straighter: lean
72-90 degrees (mean 84), height range 0.10 m, sway 0.065 m rms. So the plate model keeps the pennant up in the jet, the
added mass gives its lengthwise heave more amplitude and more content above 3 Hz, and nothing flaps: as the plan said,
self-excited flapping needs the reactive terms (option E), and the 16 Hz steps of the gas still drive most of the
motion (M2). Staging: nothing has to change for M1 (the clearance is the rod's, the strip stays within 60-89 degrees);
after M2 a longer or lighter strip, or a rod slightly off the plume's axis so the strip sits in the jet's shear, would
show more of the new lift.
**M2: time reconstruction and sub-grid turbulence (2026-11-29; re-baked against the cached fire, not re-rendered).**
`gas_sample` version 2 interpolates the fire's 16 Hz frames to the middle of each 1/60 s step, advected with the gas, and
by default adds a synthetic sub-grid velocity from a Smagorinsky estimate. Measured the same way (t >= 0.5 s, free-edge
mean; m3a.11 as committed / + time interpolation / + turbulence, the 0.58 m strip on the axis): edge height range 0.174 /
0.163 / 0.162 m; lean 63-89 / 64-90 / 64-89 degrees (mean 81, 81, 81); high-passed sway 0.095 / 0.094 / 0.096 m rms;
share of the height's variance above 3 Hz 0.53 / 0.55 / 0.52, above 8 Hz 0.012 / 0.010 / 0.011 (4.0 / 3.4 / 3.8 mm rms);
clearance to gas above 1000 K 0.142 m in all three (the rod). Bake 31 / 35 / 40 s (the turbulence adds about 15 %).
`time_interpolation=hold turbulence=none` bakes the committed m3a.11 frames exactly. So the 16 Hz steps were not what
held the pennant still: interpolation removes a little content above 8 Hz and the turbulence returns about as much. The
Smagorinsky energy around the pennant is about 0.07 m^2/s^2 (median; 0.22 at the 90th percentile), about 0.2 m/s per
component, but those eddies are smaller than one 3 cm cell and are carried past the strip at 30-65 Hz, so over a 1/60 s
step they mostly average out (inferred from the estimate, consistent with the measurement). **Restaged:** the strip is
0.68 m long (36 rows) and its rod 0.06 m off the plume's axis (y = 1.10), so it stands in the jet's shear: sway 0.108 m
rms, lean 60-89 degrees (mean 79), edge height range 0.25 m, lateral range 0.20 x 0.45 m, share above 3 Hz 0.11 (the
motion moves to larger, slower sways), highest vertex 2.23 m, clearance 0.145 m; bake 45 s, 241 frames.
A 0.75 m strip (on the axis, or 0.06 m off it) sways a little more (0.12 m rms) but reaches 2.29 m, close to the top of the
frame; 10 g/m^2 instead of 15 changes almost nothing (the added air mass is about ten times the silk's), and a 0.75 m,
10 g/m^2 strip stopped at 0.35 s in crumpled self-contact (Newton residual 2e8 m/s^2; it finishes without
self-collision, with 135 halvings). Still no flapping: that needs the reactive terms (option E).
**Look pass 2 (2026-11-29; no fire or cloth change, both caches hit).** The first final had a hard shadow of the rod and pennant on the wall at flame height
(the moon directional light, a ghost pennant behind the flame), a cool halo beside the silk (the `pennant_rim` spot in the haze), a small pale pennant and a frame
too dark to read. Changes: the moon and the spot are removed; the soot above the flame shades the silk from the flame's direct light, so the silk is lit by a
large, low, soft warm `rect_light` (`floor_bounce`, exitance 0.18, facing up in front of the hearth, below the frame: a stand-in for floor and hearth bounce, not
a solved light), whose shadows of the rod and pennant fall high on the wall and out of frame; the wall moves from y 2.6 to 2.2 so the flame's glow reads on it; the
silk is a deeper saffron (warp 1.0 0.50 0.08, weft 1.0 0.72 0.22); PNG exposure +9.3 EV (was +8); camera `1.95 -1.10 0.40` looking at `1.50 1.10 1.02`, `fov` 57.5 (fire
left of centre, ring and the pennant's top in frame; the look-at and `fov` were 0.95 and 54 until the pennant was lengthened to 0.68 m, whose top, 2.22 m at its highest in the
animation, then left the picture: the shift and the wider `fov` keep the top 5% of the height below the edge with the ring as far from the bottom as before). Tried and dropped: an omni light at the flame tip (a bright ball in the
medium), an omni light in front (a second hard pennant shadow beside the first), a camera-side moon (flat). Still not done: the pennant is small and about 0.5 m above
the flame tip, which the fixed rod height and strip size leave. Renders (same method, from that bake's scratch caches): stills 14 min each (256 spp, 1920 x 1080), animation 1 h 35 min;
the previous look is in `rendered/showcase/hearth/final_look1/` and `movies/previous/hearth_1080_look1.mp4`.
**Look pass 3 (2026-12-04; no fire or cloth change; the pennant re-baked under `cloth.shell m3a.13` is byte-identical to the cached one).** "Why no visible black smoke?": the soot column is dark against a dark wall, and a soot
stain was painted on the brick behind it. Tested: a soft warm wall wash from above (a `rect_light` out of frame, exitance 0.01-0.5) brightens the wall but erases the column
(the wash is not shadowed by the smoke), and even a bright wall shows no dark column in the camera's line, so the smoke is thin across its width; what shows is its shadow on
the wall lit by the flame (the flame sits in the column, so the shadow falls behind it). So the stain is removed from the brick painter and the PNG exposure is +10.0 EV (was +9.3):
the smoke reads as a dark column above and behind the pennant, the flame is not blown out and the room is still fire-lit. It does not show as a dark body between the flame tip and the pennant.
The paragraph below is the earlier slow-motion cut (kept in `rendered/showcase/hearth/final_slowmo_16fps/` and `movies/hearth_slowmo_16fps.mp4`).

**Final (measured).** Fire tier 8 (69 × 69 × 106), fast mode, window to 2.07 s, 18 frames: **1,698 s** (28 min) of Metal,
**2.65 GB** RSS, no retries; pennant 19 × 37 at 60 Hz, 64 frames: 8 s, 0.55 GB, Newton converged every step (no
halving, none unconverged, no projected steps). Hero (a puff with the pennant lifted over the flame) 1920 × 1080,
spectral, 256 spp, 16 wavelengths → **`rendered/showcase/hearth/final/hearth_denoised0036.png`** (and `.exr`);
animation 960 × 540, spectral, 32 spp, 64 frames (play at 16 fps for the quarter-speed shot) →
`rendered/showcase/hearth/final/anim/`. Render times: hero 13 min (793 s), animation 30 min. Improve: the smoke column is dark on a dark wall and
reads only faintly; the pennant is small in frame; a longer pilot window would give a longer shot without slow
motion (done as round 3: `pilot_duration`).

## Cloth weight and shimmer (2026-11-28)

**The complaint.** Watching the six movies, the owner: the cloth "seems to shimmer a lot like it has instability",
then "actually not instability, it's like it has no weight". In `unveiling` the silk, once off the orb, swung as a
flat panel up toward horizontal; in `conjurer` the canopy showed blocky light and dark patches that flickered.

**Measured (scratch tests and the shipped caches; tools: a cache reader over `manifest.cbor` and the `RISEMESH`
frames).**

| Candidate | Measurement | Verdict |
|---|---|---|
| Gravity, mass, the drag law | a 1.0 x 0.9 m silk-lightweight sheet dropped flat: free fall 9.569 m/s at 1 s against 9.81 (the 0.05/s mass damping exactly: g/alpha (1 - e^-alpha t)); with `drag_coefficient 1.2` terminal 0.980 m/s against sqrt(2 m'' g / (rho C_d)) = 0.977; dropped edge-on with drag it falls at the vacuum rate (the drag is along the normal only); hung from an edge it comes to rest vertical (centre of mass 0.450 m below the pins) | correct; not the cause |
| Rayleigh damping | alpha 0.05/s: time constant 20 s against a 1.5 s pendulum; with damping off the same swing peaks at 80, 74, 67 degrees instead of 77, 65, 61 | negligible (it does damp rigid motion, 2.5% of a free fall at 1 s, harmless at this size) |
| **No air** | `drag_coefficient` defaults to 0 and none of the showcase cloth set it (only `hearth`'s pennant has drag, from the fire through `aerodynamic_drag`). Hung from an edge and released level, silk-lightweight swings to 77 degrees past vertical, then 65, 61, 61, 58, 53 (period 1.7 s: the rigid-plate pendulum, 2 pi sqrt(2L/3g) = 1.55 s, lengthened by the amplitude), a flat panel the whole time. In the `unveiling` cache the hem slid off the orb at 3.1 s and the sheet then swung between +46 and -36 degrees for the rest of the shot; the `conjurer` canopy's centre bounced between 0.77 and 1.0 m at 2 Hz and was still bouncing 0.16 m peak to peak at 3 s | **the cause of "no weight"**: fabric is dominated by air broadside (at 1.5 m/s the drag pressure on a sheet, 1.6 Pa, is 2.4 times the weight of 70 g/m^2), so a vacuum swing reads as a stiff, massless board |
| Choreography (`unveiling`) | the rod moves at a constant 0.46 m/s (1.8-3.4 s) then 0.27 m/s: the big swing was not the rod but the hem's release from the orb, undamped | the rod is fine; the release needs air |
| Shimmer in the simulation | pinned silk draped over the orb, nominally at rest (frames 41-49): median normal change 2-3 degrees per frame, median second difference of position 0.7-1.1 mm (about 0.9 m/s^2), no frame-to-frame sign flips; `conjurer` frames 61-65 (2 s after the toss): 6-7.5 degrees, 7-16 mm (the trampoline bounce) | a slow crawl and the undamped bounce, not buckling that pops between two states |
| Shimmer in rendering (`conjurer`) | frame 22 at 960 x 540, 256 spp, no denoiser: the patches are the same with `face_normals TRUE`, with a Lambertian in place of the weave and at 128 and 256 spp, and vanish when the spot light is removed. The spot (0.3 2.2 2.6, aimed through the canopy) met 19% of the canopy's triangles at under 10 degrees; 0.9% had a facet and smooth normal on opposite sides of it (the shadow-terminator case) | **grazing hard light**: the spot's shadows of the mesh-scale undulations (median neighbour-normal angle 2.4 degrees, 2 cm triangles) have triangle-stepped edges, and they move with every undulation. Not normals, not the weave's tangent frame, not the denoiser |
| Playback | caches are 30 Hz for 30 fps (`hearth` 60 Hz for its 1/60 s frames); the mesh plays the nearest frame | not a source |

**Changes (scene level only; the solver was not touched).**

- `unveiling`: a heavy silk satin, `material_density 0.14` (about 32 momme charmeuse) with `material_bend_warp 3e-6`,
  `material_bend_weft 2.5e-6`; `drag_coefficient 1.0`; the silk gathered onto the rod (`size_u 1.111`, `stretch_u 0.9`:
  1.11 m of silk on 1.0 m, so it hangs in vertical folds rather than as a flat sheet); `substeps 16`,
  `newton_iterations 100` (a gathered start is a compressed sheet: at 0.8 the Newton solve failed at once, at 0.9 with
  the default 8 substeps it failed at 61 x 61). In a scratch test the same weight and drag (0.15 kg/m^2, C_d 1.0)
  released from level reaches vertical in 0.7 s, overshoots by 16 degrees, then 9 and 5: falls, swings and settles.
- `conjurer`: the same satin and drag; the silk mesh 49 x 49 to 61 x 61; relit: the spot comes from the front low
  enough that its cone passes under the canopy (its pool now lies on the boards and the curtain base behind the
  props), and a soft box above the front (`canopy_key`, 1.2 x 0.8 m) keys the silk. Footlights and rim unchanged.
- `hearth`, `honey`, `cascade`: unchanged. `hearth`'s chiffon pennant already has air (the fire's gas through
  `aerodynamic_drag`, normal coefficient 1.2; since m3a.11 through `gas_sample` and the plate model) and is meant to be tossed; `honey`'s linen and `cascade`'s awning are
  pinned all round and loaded by liquid, and are still (median normal change 0.01 and 0.1 degrees per frame).

**Result (final caches).** `unveiling`: after the hem leaves the orb (3.0 s) the silk reaches vertical in 0.4 s, overshoots by
6.5 degrees and swings back by 6 (was +46 / -36 degrees); draped at rest the median normal change per frame is
0.9-1.1 degrees (was 2.2-2.8), the second difference 0.5-0.66 mm (was 0.72-1.15). `conjurer`: the canopy centre's bounce,
peak to peak over each half second from 1 s, is 0.13, 0.08, 0.05, 0.04 m (was 0.26, 0.23, 0.19, 0.16 m); frames 61-65: 1.3-2.3 degrees and 2-3.4 mm
per frame (was 6-7.5 degrees and 7-16 mm); at the hero frame the median neighbour-normal angle is 1.4 degrees (was 2.4)
and the old spot would meet 8.8% of the triangles under 10 degrees (was 19%); the new key leaves no stepped patches.
In the movies (960 x 540, 8-bit luma), the mean frame-to-frame change over the canopy in frames 50-88 is 2.95 levels
(was 11.1); `unveiling` draped at rest (frames 30-50), whole frame, 0.27 (was 0.36). Contact sheets before and after:
`rendered/showcase/movies/sheets/{before,after}_{unveiling,conjurer}.png` (every 6th frame).

**Recommended solver changes** (at the time not made; (1) and (2) are **done in `cloth.shell` m3a.9**, 2026-11-28:
`drag_coefficient` defaults to 1.2 and `air_density` to 1.225 kg/m^3, drag is a predictive condition with its own
evidence, and `silk-charmeuse` is a built-in record (0.14 kg/m^2, bending 3e-6 / 2.5e-6 N m, stretch and shear as silk-lightweight: a
stiffer membrane, tried first at 1600 / 1200 N/m, failed the gathered `unveiling` start's first Newton solve); [Parsers README](../src/Library/Parsers/README.md) "Cloth that reads as fabric"). (1) Default `drag_coefficient` to about 1.0 (air at 1.2 kg/m^3) rather than 0, so a cloth in open air is
in air unless the author says otherwise; the drag law already matches the terminal-velocity check above, so it could
also lose its "explicit and unvalidated: preview only" note (the predictive conditions would then need drag on their
list). (2) A heavier silk record beside silk-lightweight (e.g. `silk-charmeuse`: 0.14 kg/m^2, bending 3e-6 / 2.5e-6
N m, stretch and shear as silk-lightweight), since a heavy drape is the common use. (3) Optionally drop the mass
term of the default Rayleigh damping (alpha 0.05/s slows a free fall); it is too small to matter here.

**cloth.shell m3a.9 (2026-11-28): the scenes on the new default.** `unveiling` and `conjurer` take `material
silk-charmeuse` and the default air (C_d 1.2, 1.225 kg/m^3; were overrides on silk-lightweight and C_d 1.0 at 1.2 kg/m^3);
`honey`'s linen and `cascade`'s awning take the default air (they are loaded by liquid; the air acts on their dry
side); `hearth`'s pennant sets `drag_coefficient 0` because `aerodynamic_drag` already takes the drag on the velocity
relative to the room's gas (the default would count the air twice). Proof bakes with m3a.9 (scratch caches, machine
shared with other work, no renders): `unveiling` 31 x 31, 56 s, 0.18 GB, 1 step halving, none unconverged; after the hem
leaves the orb the silk swings to 10.8 degrees past hanging, then -2.2, -3.5, +2.4 (settles); `conjurer` 31 x 31,
191 s, 0.23 GB, no halving, the canopy centre's bounce after 1 s 0.78-0.88 m, from 2 s within 0.79-0.84 m; `hearth`
pennant 13 x 25 against the existing proof fire cache, 4.5 s, no halving; the rain-staged `cascade` (then named `monsoon`) 272 s, 1.0 GB, the awning no
halving, rotation stretch up to 0.38%; `honey` 903 s, 0.65 GB, the linen no halving, rotation stretch up to 0.089%.
No warnings. A stiffer charmeuse (stretch 1600 / 1200 N/m) failed `unveiling`'s gathered start in its first Newton
solve, so the record keeps silk-lightweight's stretch and shear. Final re-bake (2026-11-28/29): `conjurer`, `honey` and
`cascade` re-baked and re-rendered with the animation work (their sections above); `tide` re-rendered only; **`unveiling`'s
final bake fails** (Newton residual 10.2 m/s^2 at frame 3 of 151), so its final, hero and movie are still the m3a.8 ones;
`hearth` was not touched.

## Engine requests

1. **Cloth-rigid coupling for analytic bodies (blocks body-body contact under cloth).** `rigid_surface` requires the
   cloth's `collider_port` mesh to have the rigid body's own surface topology (`RigidBodySurface`: an analytic
   sphere is an icosahedron subdivided once, 42 vertices). No scene geometry tessellates to it: an
   `indexedmesh_geometry` with exactly those vertices and triangles is renumbered by `TessellateToMeshEx`
   (first-seen order) and is refused ("the accepted port is not a mesh on this body's surface (topology)"); adapter
   parameters cannot carry `vertices=`/`triangles=` from a scene (the `key=value` parser makes strings). So a body on
   cloth must be a `body_object` (mesh body), and mesh bodies take no body-body contact. Minimal repro:
   `rigid_simulation { body ball sphere 0.04 ... }` + `cloth_simulation { collider_port ball }` with a
   `sphere_geometry` object `ball` + `connect drop.body_state -> sheet.collider_surface via rigid_surface body=ball`:
   status reports the topology refusal. Request: let `collider_port` take the body's own surface (e.g.
   `collider_port body:<name>`), or body-body contact for mesh bodies (convex hull).
   **Done (M9 engine agent, 2026-11-27; [Parsers README](../src/Library/Parsers/README.md) "Coupling (M6)"):** an analytic body takes its
   coupling surface from a scene object with the body option `surface <object>` (`rigid_simulation { body ball sphere
   0.04 ... at x y z surface ball }`, the object placed at the body's initial pose); `collider_port ball` then has
   that surface's topology and the body keeps sphere/box/cylinder contact with other bodies and planes.
2. **Liquid inflow (an emitter).** A pour, a tap or rain needs liquid added over time (`source box|sphere ...
   velocity v [start s] [end s]`); only initial regions exist, so the honey "rope" is a pillar released at t = 0 and
   the rain a single slab.
   **Done (M9 engine agent, 2026-11-27; [Parsers README](../src/Library/Parsers/README.md) "Liquid inflow sources and drains"):** `liquid_simulation` fields
   `source <name> box|cylinder|sphere ... speed v [direction ..] [start s] [end s] [schedule t f ...] [drops nx nz r
   period]` (rain from a box) and `drain <name> <shape>`; works with viscosity, bodies and sheets.
3. **A transform for `fire_medium` (or a placed `fire_simulation`).** The fire sits in its own frame (z up, burner at
   1.06, 1.06, 0 m); a scene must be authored around it in that frame. A translation/rotation would let a y-up scene
   place the burner.
4. **Fire light under the Pel path tracer** (or a loud warning): with zero soot the Pel integrator draws the fire black
   while the log only says it uses "the approximate Pel preview".
5. **Cloth-body contact inside a liquid group.** In `cascade` the floats and the awning never touch; a body falling on
   a sheet inside liquid passes through it (there is no contact between them in the liquid group).
   **Open (assessed by the M9 engine agent, 2026-11-27; [proposal §5](SIMULATION_IN_RISE_PROPOSAL.md)):** not contained;
   needs a second load input on `rigid.bodies` (the liquid already feeds `body_load`), the cloth's collider contact
   inside the liquid's linearised copy of the cloth, and implicit cloth-body iteration beside an owned exchange (the
   group refuses sub-iterations there). The 862 barrier holes of the rain-staged `cascade` (then named `monsoon`) were the check misjudging faces a sagging sheet
   crosses twice, not holes (the check was fixed with the inflow sources; it now reports 0).

## Set dressing (2026-11-30)

The plain sets (boxes, planes, a plain pedestal, tank, kerb and stool) were replaced with modelled ones. All of it is
**render only**: no simulation reads any of it, every `rise_sim status` key is unchanged (checked against the final
caches for all six scenes), so the existing caches still serve and nothing is re-baked. Dressing near simulated
motion stays inside the colliders or bodies, or outside the liquid domain. This was checked against every cached
frame of every scene: a render of every 5th frame plus direct distance tests on the cached cloth and liquid meshes.

- `unveiling`: a moulded black-marble pedestal (SDF, tessellated once) whose outer envelope is exactly the silk's box
  collider (base and cap fill it, the panelled shaft is set in 2 cm), a turned brass cradle under the orb, turned
  finials parented to the rod (they ride its timeline; the silk never comes within 0.1 m of them), dark oak boards
  with real 3 mm joints (tops on the floor collider), a panelled dado and lime plaster on the far wall.
- `conjurer`: stage boards with real joints, a 29-pleat displaced velvet backcloth (`fabric_material velvet`), a
  swagged velvet valance with a gilt braid and tassels, gilt cords and beads rigging the four pinned corners (no
  silk triangle crosses a cord, cord radius + 4 mm, in any of the 91 frames). The props are unchanged: their meshes
  are the coupling surfaces.
- `tide`: toy blocks with eased edges and a turned spool, a moulded toy boat (all inside their bodies' shapes; paint
  worn to beech on the arrises via `convexity`), rippled sand (shading relief only: the sand is the liquid's floor),
  an oak-and-iron frame round the glass, oak table boards.
- `honey`: a mitred, moulded walnut frame (one SDF bar turned four ways) whose rebate lip covers the linen's pinned
  edge, turned legs, a dipper with seven deep grooves and a skin of honey on its head, oak table boards, a tiled
  splashback with an oak rail, lime plaster (the honey pool stays within 0.105 m of the centre; the lip starts at 0.16 m).
- `cascade`: two courses of ashlar with a bullnosed coping, a zellige tile lining flush with the liquid domain's floor
  and walls, sandstone paving, a moulded toy boat, banded floats, and an iron frame for the awning. Its side rails and
  posts stand outside the domain (|z| = 0.27): the bag's water spills over the canvas's side edges out to the domain
  walls, so a rail along the canvas edge stood in water in about 90 frames.
- `hearth`: limewashed brick (about 2,000 instanced bricks), slate flags, a ring of twelve
  firestone voussoirs, a turned oak stool with splayed legs and stretchers, wrought-iron arms carrying the pennant rod
  from the wall (0.27 m or more from the pennant in every frame). The fire setup is untouched.

Repeated pieces are instanced (`source` with `count_u`/`count_v` and per-copy `expr()` positions, scales and
`object_random`); a template that is not itself one of the copies is parked out of sight under the floor or behind
the wall. Board and flag courses each take one length and joint offset per row, hashed from the row index. SDF parts
seen large are tessellated once through a zero-amplitude `displaced_geometry`, which renders the same and costs less.

Per-frame render time, 960 × 540, 64 spp (`hearth`: spectral, 16 spp), 7 threads, before and after renders of the
same frame back to back on a shared machine:

| Scene | Before (s) | After (s) | Ratio |
|---|---|---|---|
| `unveiling` | 32 | 55 | 1.7 |
| `conjurer` | 32 | 58 | 1.8 |
| `tide` | 41 | 45 | 1.1 |
| `honey` | 37 | 85 | 2.3 |
| `cascade` | 62 | 127.5 | 2.05 (two pairs, heavier load) |
| `hearth` | 52.5 | 59 | 1.1 (two pairs, heavier load) |

The machine was shared, so absolute times vary by up to about 2x between passes; the ratios held within about 0.3
across three passes. The instanced scene text renders in the same time as the same set written out object by object
(`unveiling` 70 s and 70 s back to back). Most of the added cost is the procedural wood, stone and plaster colour
fields on large surfaces, evaluated at every bounce, not the geometry. The board floors carry no grain relief: at
these distances it was invisible, and dropping it cut `unveiling` by about 16 %. Applied to the 1080p animations of
2026-11-29/30, the ratios put `honey` near 5.5 h, `cascade` near 4 h, `unveiling` near 4 h, `conjurer` near 3 h,
`tide` near 3 h and `hearth` near 2 h on the same machine.

## Final round: measured (summary)

All on the 16-core machine, binaries of `cc746ac42` (M9) and, for `unveiling` and `conjurer` after the cloth-weight
round, `0e911fac8`; liquid bakes with `threads 8`; RSS is `/usr/bin/time -l`'s peak. Every animation is numbered PNG
frames (`<scene>_denoisedNNNN.png`) in `rendered/showcase/<scene>/final/anim/` and an MP4 in
`rendered/showcase/movies/` (`ffmpeg -framerate 30 ... -c:v libx264 -pix_fmt yuv420p -crf 16 -preset slow -movflags
+faststart`; `hearth_slowmo_16fps` at 16 fps, `hearth_1080` at 24 fps); the movies before the cloth-weight round are in `rendered/showcase/movies/previous/`.

| Scene | Final simulation | Bake (wall) | Peak RSS | Progress detail | Hero (1920 × 1080, 512 spp) | Animation (960 × 540, 64 spp) |
|---|---|---|---|---|---|---|
| `unveiling` | `silk-charmeuse` 0.14 kg/m², default air (C_d 1.2), gathered, 61 × 61, 151 frames (m3a.10; m3a.8: 370 s, 13 halvings; m3a.9 failed at frame 3) | 753 s | 0.57 GB | 16 halvings, none unconverged, 102 block-Jacobi fallbacks, no warning | frame 85, 10 min (shared) | 151 frames, 49 min (shared) |
| `conjurer` | `silk-charmeuse`, default air, 61 × 61, 91 frames (m3a.9) | 471 s | 0.66 GB | no halving, none unconverged | frame 22, 9 min 37 s | 91 frames, 28 min (temporal filter) |
| `tide` | earlier round: 128 cells, 121 frames at 30 per s (cache kept; re-rendered 2026-11-28); the 241-frame slow motion (2,502 s, 1.52 GB) is in its section | 3,106 s | 4.97 GB | no warning, no clamped faces; rim drain 0.21 L | frame 10, 11 min | 121 frames, 57 min (temporal filter) |
| `cascade` | earlier round, the rain staging (then `monsoon`): 128 cells, awning 41 × 35, default air, 121 frames (m3a.9); the 192-cell pour is in its section | 1,577 s | 2.54 GB | rotation 0.95%, linearisation 0.45%, holes 0 | frame 75, 8 min 13 s | 121 frames, 34 min (temporal filter) |
| `honey` | 96 cells, linen 33 × 33 at 1.0 kg/m², default air, 151 frames (m3a.9) | 3,174 s | 1.17 GB | rotation 0.15%, linearisation 0.16% (the 128-cell bake warned at 1.8%: not shipped) | frame 70, 8 min | 151 frames, 45 min (temporal filter) |
| `hearth` | fire tier 8, window 2.5-6.5 s, 65 frames (sustained pilot); pennant 19 × 31 at 60 Hz | 5,688 s (fire, Metal) + 54 s | 2.94 GB | fire: no retries; pennant: no halving, none unconverged; clearance to 1000 K gas 0.142 m min | frame 48, 256 spp, 16 min | 96 frames, 1920 × 1080, 16 spp, 1 h 38 min |

The `hearth` row is the 2026-11-28 real-time restage; the earlier slow-motion cut: fire tier 8, window 1.0-2.07 s, 18 frames, 1,698 s of Metal, 2.65 GB; pennant 19 × 37, 8 s; hero frame 36, 13 min; animation 64 frames (32 spp), 30 min.
The hero and animation times above are for the sets before the 2026-11-30 set dressing (see "Set dressing" for the
per-frame cost now).

## Tests and the corpus

- `tests/data/cst_derive_golden.txt`: one line per new scene (regenerated with `CstDeriveGoldenTest --generate`, no
  cache directory exported, so the scenes derive unbaked; only the six Showcase lines change). A scene edit changes its
  line: regenerate after editing a showcase scene (2026-11-30, the set dressing: the six Showcase lines regenerated
  from the repository root with `RISE_MEDIA_PATH` the repository root and no cache directory exported; only those
  six lines moved, and `--full` verify reports 511 match, 0 drift).
- Scene sweeps: `CstDeriveGoldenTest` enumerates tracked `scenes/*.RISEscene` (derive only, no bake, no render);
  `run_scenes.sh` covers `scenes/FeatureBased/` only, so these scenes are not rendered by it.

## Verified, inferred, not done

- **Verified (run).** Every proof and final bake and render listed above (logs beside the frames:
  `rendered/showcase/<scene>/<mode>/driver.log`, `bake_*.log` with `/usr/bin/time -l`, `status.txt`, `render_*.log`);
  the progress-detail lines quoted per scene; every hero frame looked at at full size; the candidate frames for each
  hero re-picked on the final caches (the finer meshes and grids shift the timing by a few frames); the golden lines
  (only the six Showcase lines move) and `run_all_tests.sh --tier fast --filter 'CstDerive*,Scene*'` (17 passed).
  Cloth-weight round (2026-11-28): the scratch physics tests and cache measurements quoted in "Cloth weight and
  shimmer"; the `unveiling` and `conjurer` final bakes, heroes and animations, their MP4s rebuilt with the encoding
  above and watched as contact sheets; the lighting diagnosis at 960 x 540 without the denoiser; the two golden lines
  regenerated (only they moved) and the same 17 tests passed.
- **Inferred.** That a heavy satin with C_d 1.0 is the right look for the owner's "no weight" (judged from the
  contact sheets, not by the owner); that the `tide` corner film is a numerical wall jet rather than physics (from its thinness and its
  appearance only at 128 cells); that the `honey` warning at 128 cells comes from the rope's landing (the only impact).
- **Not done.** A `honey` rope that coils (needs a finer grid
  than a warning-free bake allowed); the larger certified fire for `hearth` (scoped in SIMULATION_FIRE_LOOK.md, not
  done); the round-1/2 proof frames of `hearth` show the pennant at its earlier 1.22 m rod height.
- **Builds.** Proof and final caches were baked with four binary copies (`cc071c604`, `1b4f924db`, `cc746ac42` for
  the M9 scenes, and the fire-version-4 thin-LTO build of `65e4b5838` for `hearth`); non-fire bytes are the same across
  them, but a partial cache resumes only with its own build.
