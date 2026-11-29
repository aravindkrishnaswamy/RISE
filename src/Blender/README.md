# Blender Renderer Sidecar

This directory contains a Blender renderer integration for RISE that lives entirely outside the core library.

The structure mirrors the host-bridge style of
[`src/3DSMax`](../3DSMax): Blender-specific code stays in `src/Blender`, while
the bridge builds scenes through RISE's public APIs
([`src/Library/RISE_API.h`](../Library/RISE_API.h),
[`src/Library/Interfaces/IJob.h`](../Library/Interfaces/IJob.h) and
`IJobPriv.h`).  It is not limited to them: it links `librise` statically and
also uses library internals -- the interactive viewport
(`Rendering/InteractivePelRasterizer.h`, `AOVBuffers.h`, and
`Implementation::Scene` for in-place object moves), the `.RISEscene`
export (`Parsers/ChunkParserRegistry.h` / `ChunkDescriptor.h` for parameter
validation, `Utilities/DiskFileWriteBuffer.h`, `MediaPathLocator.h`), and
others such as `Shaders/AdvancedShaderWiring.h`, `Managers/GenericManager.h`
and the `Utilities/*Config.h` render configurations (see the bridge's
`#include` list).

## Layout

- `addons/rise_renderer/`: Blender Python add-on and `RenderEngine` registration.
- `native/`: Small shared-library bridge that feeds Blender scene data into a RISE `IJobPriv` and returns RGBA pixels back to Blender.

Image dimensions in the native ABI are 32-bit integers. RGBA channel counts,
byte sizes, and offsets use checked native `size_t` arithmetic, including preview
regions; there is no separate 32-bit channel-count limit. Images that cannot fit
the host's native storage or container limits are rejected, and allocation or
callback exceptions become a failed render with an error message at the C boundary.

## Supported Scope

- Final renders through Blender's external `RenderEngine` API.
- RISE-specific property panels: the Material tab's Surface / Volume outputs, the World tab's Surface / Volume, the Light tab's light and beam-shape settings, and the View Layer's render passes (`ui.py` `RISE_*_PT_*`), plus Blender's own material-slot, preview and camera depth-of-field panels.  The Shader Editor is available under RISE (`bl_use_shading_nodes_custom = False`), so materials and worlds are edited with Blender's own nodes.
- Evaluated mesh export, per-material triangle splits, object instancing, image-driven tangent-space normal-map modifiers, and bump-map modifiers (a Blender Bump node exports through the ABI-frozen `AddBumpMapModifier` entry point, which since 2026-09-06 registers a `relief_modifier` in the UV domain -- see `docs/RELIEF_MODIFIER_DESIGN.md` §7.5).
- Direct Principled BSDF translation for base color, metallic, roughness, specular (IOR level and tint, DL-151), transmission, IOR, emission, anisotropy, sheen (`fabric_material`, DL-18), coat (`coated_material`, DL-186), subsurface (`randomwalk_sss_material`, DL-186 -- a SEPARATE model, not a coat-style wrap; see `docs/BLENDER_MATERIAL_TRANSLATION.md` "Coat and Subsurface"), thin film (Blender 4.2+, ABI v18: a `ggx_material` `thinfilm` base over the opaque material -- a metal substrate uses Cycles' own Gulbrandsen estimate applied per wavelength -- and a one-layer AR coating on glass), transmission dispersion (Blender 5.3 / OpenPBR, ABI v18: a Cauchy IOR curve on the dielectric -- true dispersion under the Spectral integrators, per-channel under Pel), and direct image-driven bump/normal maps.  See `docs/BLENDER_MATERIAL_TRANSLATION.md` "Thin film and dispersion".
- Blender `Curves` hair object export: evaluates curve geometry, stages temporary `.hair` strand files, and translates `Principled Hair BSDF` (direct coloring, melanin concentration, or absorption coefficient) to `hair_material` + `hair_geometry`.
- PNG, JPEG, HDR, EXR, and TIFF image textures when the local RISE build has the matching texture readers enabled.
- Homogeneous participating media on material and world volume outputs.
- Heterogeneous VDB-backed volume objects driven by the `density` grid, exported through a temporary slice cache.
- Point, spot and sun lights, area lights as real emitting panels (square / rectangle / disk / ellipse meshes with a Lambertian luminaire, exitance = power / the panel's world area), Blender's `exposure`, colour temperature and "Normalize" (off: point/spot power x 4 pi r^2 or x4 at radius 0, sun x pi sin^2(angle/2), area x its area -- factors measured in Cycles 5.3).  `tools/blender_light_parity.py` compares Cycles and RISE on a white floor for 20 light cases (including non-uniform scale) with a +/-0.5% gate: all within 0.33% (point/spot) and 0.09% (sun/area) on 2026-11-14; the formulas are unit-tested in `LightMathTest`.  A genuinely sheared area light (rotated child of a non-uniformly scaled parent) keeps its stated power in RISE but not in Cycles (reported, ungated: 0.645 / 0.516).  See `docs/BLENDER_MATERIAL_TRANSLATION.md` "Lights".  The world as an environment light: an Environment Texture becomes an image-based radiance map, a uniform Background (or, on Blender 4.x, a world that does not use nodes) a uniform one. The deprecated "Approximate World" option (`use_world_ambient`, default OFF) still exports the world colour as an unshadowed `ambient_light` when enabled.
- Full integrator selector across Pel (RGB) and Spectral modes: `Path Tracing`, `BDPT`, `VCM`, and `Auto` (`auto_rasterizer` / `auto_spectral_rasterizer`), plus `[legacy]` `Pixel` (`pixelpel` / `pixelintegratingspectral`) and `[legacy]` `MLT` (`mlt` / `mlt_spectral`).
- Curated advanced ray controls for path tracing, adaptive sampling, path guiding, stability, and OIDN denoising.
- Extended SMS (`sms_extended`) is exposed as the **Extended SMS** render setting (since ABI v17); see `docs/SMS_EXTENDED_DESIGN.md` "Using extended SMS".
- Native bridge ABI/version validation (ABI v28) plus runtime capability reporting for OIDN, path guiding, and VDB volume support, live elapsed render time and `RenderETAEstimator`-driven remaining-time estimates in Blender's render header (`rise_blender_render_scene_ex`, ABI v22), render-region / Crop to Render Region support, transparent film (`film_transparent`), camera `clip_start`, fisheye panoramic cameras (`RISE_BLENDER_CAMERA_FISHEYE`, ABI v25), non-DOF perspective lens shift (`shift_x`/`shift_y`, ABI v25), Depth/Normal/Albedo AOV render passes (`RISE_BLENDER_AOV_*` via `AOVBuffers`, ABI v26), interactive 3D viewport rendering (`view_update` / `view_draw` backed by RISE's shared `InteractivePelRasterizer`, ABI v27; see "Interactive viewport" below), `RoughDielectricMaterial` / `DiffuseTransmissionMaterial` / energy-preserving Oren-Nayar (ABI v24), texture `wrap_mode`, object `particle_random`, native procedural `expression_painter` compilation (45 Cycles node types: 44 compiled in `procedural_expr.py`, `ShaderNodeBump` heights included, plus `ShaderNodeMixShader`, whose factor chain `procedural_expr.py` compiles and whose tree `exporter.py` builds as a `mix_material`; they include Voronoi / Noise / White Noise / Brick / Gradient / Checker / Wave / Magic / Image-mixed chains / `ShaderNodeGroup` / Math / Vector Math / Clamp / Map Range / Vector Rotate / Vector Transform / Object Info / Particle Info / UVMap / Vertex Color / GEOMETRY Attribute / ray-traced Ambient Occlusion `osl_ao` / Layer Weight / Fresnel / Light Path `Is Camera Ray` / New Geometry / Mix / Hue-Saturation / ColorRamp / RGB Curve / 3D Mapping), procedural 3D `ShaderNodeBump` via `ReliefModifier` (`RISE_BLENDER_MODIFIER_RELIEF`), stacked/blended modifiers (`RISE_BLENDER_MODIFIER_STACK`, `RISE_BLENDER_MODIFIER_BLEND`, ABI v23), spatially-varying dielectric transmission tint (`PainterRGBScalarPainter`), native `ShaderNodeMixShader` trees via `mix_material` (`RISE_BLENDER_MATERIAL_MIX`) with per-leaf modifiers and pass-through, and native v7 `.RISEscene` export (`rise.export_risescene`, ABI v28; see "Exporting a .RISEscene" below).
- Tested with Blender 5.3 (and the 5.2 source build); 4.x remains supported.  On 5.x the add-on never reads the deprecated `Material.use_nodes` / `World.use_nodes` (pinned True since 5.0, removed in 6.0).

## Current Limitations

- The Rendered viewport shows RISE's material-preview look (studio lighting with ambient occlusion, `InteractiveMaterialPreviewPipeline`), not the scene's own lights and world; F12 renders those.  Moving most objects is applied in place (area lights, hair, volumes and linked-Tangent meshes re-export); editing a material, mesh, area light or the world re-exports the scene on Blender's main thread (the native rebuild runs on the viewport worker), while point / spot / sun light moves and edits do nothing, since that look cannot show them.
- Node graphs compile only through the 45 supported node types (`procedural_expr.py`, plus `ShaderNodeMixShader` trees in `exporter.py`); anything else falls back to the socket default with a warning (or to **Bake Procedural Materials**).  Material slots are translated directly and GGX-first.
- Base Normal supports direct image-driven tangent-space Normal Maps, image-driven Bump, procedural `ShaderNodeBump` height graphs (ABI v20 `RISE_BLENDER_MODIFIER_RELIEF`), and stacked/blended modifiers (ABI v23 `RISE_BLENDER_MODIFIER_STACK` / `RISE_BLENDER_MODIFIER_BLEND`). Coat Normal supports its own image-driven tangent-space map. Unsupported normal-node spaces or input chains are diagnosed; these paths do not compile arbitrary normal graphs or introduce independent secondary-UV normal decoding. New shader directions preserve the primary UV decode frame independently for base and coat; legacy noattribute/global modifier layering remains unchanged.
- Mixed refracting/dielectric/volume BSDF combinations are not translated natively (non-refracting `ShaderNodeMixShader` trees with supported leaves + white `Transparent` pass-through compile natively via `mix_material` in ABI v21). Alpha masking is supported (ABI v14) and reaches legacy and modern transport.
- Alpha (constant or RGBA texture, ABI v14) maps to scalar material coverage for legacy and modern integrators. CLIP is MASK; BLEND/HASHED use stochastic BLEND. See `docs/ALPHA_COVERAGE.md` and `docs/BLENDER_MATERIAL_TRANSLATION.md`.
- Coat Normal is bridged (ABI v14); Tangent has ABI v16 independent shader-direction corner payloads; primary UV normal/coat decode stays separate. Active-UV fallback is unchanged; new second-UV nodes follow Cycles inverse-transpose/projection semantics and linked graphs use a separate Cycles export-time bake. Invalid/unwritten backend buffers abort, including the measured 4.5.7 huge-world geometry limit. See `docs/BLENDER_MATERIAL_TRANSLATION.md` "Tangent" for frame conventions, cleanup and export-time sampling limits.
- Subsurface uses a documented single-scattering-albedo APPROXIMATION (Radius/Scale/Base-Colour -> sigma_a/sigma_s), not Blender's/PBRT's own photon-beam-diffusion (Christensen-Burley) fit -- the right order of magnitude and per-channel colour bias, not a photometric match to Cycles.  See `docs/BLENDER_MATERIAL_TRANSLATION.md` "Subsurface -> `randomwalk_sss_material`" (DL-186).
- Thin film and dispersion read their socket defaults (a linked input is warned about); a film needs one substrate, so textured or partial Metallic resolves to the nearer of dielectric / metal (warned) and Anisotropic is dropped under a film (warned).  As in Cycles, Specular IOR Level sets the index a dielectric film sits on; Specular Tint is clamped to 1 and applied uniformly, where Cycles fades it toward grazing.  A metal under a film uses Cycles' Gulbrandsen n, k but RISE's exact conductor Fresnel, so it matches Cycles at normal incidence only.  Under the Pel integrators the film integrates a per-wavelength reflectance back to RGB: a saturated red metal under a vanishing film reads +14.7% on its dim green channel (grey 0.02%, gold 3.3%).  Principled Diffuse Roughness (4.3) and Thin Wall (5.3) have no RISE equivalent and are warned about and ignored.
- Procedural graphs (ABI v19 onward) natively compile **45** Cycles node types (44 in `procedural_expr.py`, plus the `ShaderNodeMixShader` tree `exporter.py` builds) — including Voronoi / Noise / White Noise / Brick / Gradient / Image-mixed chains, `ShaderNodeGroup` (up to depth 8), `ShaderNodeAttribute` (`GEOMETRY`), `ShaderNodeAmbientOcclusion` (`osl_ao`), `ShaderNodeNewGeometry`, `ShaderNodeLayerWeight`, `ShaderNodeFresnel`, `ShaderNodeLightPath` (`Is Camera Ray`), `ShaderNodeParticleInfo`, `ShaderNodeUVMap`, `ShaderNodeVertexColor`, `ShaderNodeRGBCurve`, 3D Mapping, Math, Vector Math, Clamp, Map Range, Vector Rotate, Vector Transform, Object Info, Mix, Hue/Saturation, ColorRamp RGB/HSV/HSL, Invert/BrightContrast/Gamma, and Separate/Combine XYZ/Color — across supported Principled sockets, dielectric `tau`, `ShaderNodeMixShader` weights, and `ShaderNodeBump` heights. `ShaderNodeTexChecker`, `ShaderNodeTexWave` and `ShaderNodeTexMagic` compile natively too; untranslated sockets warn and fall back to defaults; use **Bake Procedural Materials** if you want Cycles to bake them to PNGs.
- Without a thin film, Specular Tint (like Specular IOR Level) has no effect at `metallic=1` (with a film, the tint feeds the metal substrate's n, k) -- RISE's F0 formula routes both through the dielectric branch of its base_color/F0 lerp only, so it does not reproduce Blender 4.x Principled's additional metallic-edge (F82-style) tint from the same socket.  See `docs/BLENDER_MATERIAL_TRANSLATION.md` "Specular Tint" (DL-151).
- Lights are not hidden from camera rays: Cycles' light objects default to `visible_camera = False`, but a RISE area-light panel is an ordinary emitting object and shows up in frame (RISE object visibility is all-or-nothing).  Area-light Spread below 180 degrees is ignored (warned); point/spot Radius and the sun's Angle only enter through the Normalize-off power -- the lights themselves stay deltas, so shadows are hard.
- World surface graphs are reduced to an environment light: an Environment Texture (optionally gated by Light Path > Is Camera Ray), a uniform Background colour, or, for procedural skies, a sky-tinted uniform placeholder plus a synthesised sun; bake procedural worlds to an HDR for an exact match. World volume nodes are exported as participating media.
- Heterogeneous media currently treat color and emission as uniform coefficients modulated by the exported density field.

## Interactive viewport

`view_update` / `view_draw` run on Blender's main thread, so they only export
and draw; everything slow runs on one worker thread per viewport
(`viewport.py`):

- **Depsgraph updates are classified** (`viewport.classify_depsgraph_updates`,
  after Cycles' `BlenderSync::sync_recalc`): a selection change does nothing; a
  transform-only change is checked against the last export's per-instance
  records (`exporter.scan_viewport_instance_snapshot` /
  `plan_viewport_transform_update`; a snapshot equal to the last one, as after
  a selection click, does nothing) and becomes an in-place move
  (`rise_blender_viewport_set_object_transforms`, ABI v28, the SceneEditor
  live-transform chain); data the exporter never reads (compositor node
  trees, Freestyle line styles, Text, Sound, Speaker, Mask, MovieClip,
  Palette, Brush, annotations and Grease Pencil data) is ignored; a Grease
  Pencil object counts in full only with an active (viewport-enabled)
  Geometry Nodes modifier (the only way it can make what RISE renders); without
  one its updates are a scan when it generated instances at the last snapshot
  (so removing, applying or disabling that modifier still drops them) and
  nothing otherwise (drawing strokes costs no scan); anything else
  is a full export handed to the worker.  Each instance is handled by the
  type of what it renders, not its owner's: a mesh realized by Geometry
  Nodes on a Grease Pencil object is exported and moved like any mesh.
  On a frame change (playback, scrubbing) Blender reports every animated
  object as a shading update and every Action as updated; there, a geometry
  object's shading-only update is checked the same way, with each instance's
  object-level shading inputs (Object Info colour and pass index, ray
  visibility, material slots) in the snapshot, so a keyframed move is applied
  in place while an animated object colour still re-exports; an animated
  Empty / Armature / Lattice (which RISE renders nothing for; a posed
  armature reports a geometry update too) is a scan, its effect arriving as
  the moves -- or, for a deformed mesh, the geometry updates -- of the
  objects it drives.
  Point, spot and sun lights are not tracked at all: the viewport's
  material-preview look (albedo + AO) cannot show them, so adding, moving,
  editing or removing one needs no export (an area light is an emitting
  panel and re-exports, and an area light switched to point / spot / sun
  re-exports once, to drop its panel).  World edits still re-export.
  Moving an area light (its panel), hair, a volume or a mesh with a linked
  Tangent graph (baked per instance in world space) still re-exports, since their data depends on
  the transform.  For a linked-Tangent mesh that export runs its Cycles bake
  (a background Blender process) on every drag step, so each drag step waits for that process;
  the scan itself walks every instance in Python on each transform update (measured 8.6-8.8 us per instance: 8.8 ms at 1k instances, 86 ms at 10k; method in the `exporter.scan_viewport_instance_snapshot` docstring).
- **The worker** builds the native session, applies moves, renders a 1-spp
  frame as soon as the view or scene changes and, once nothing has changed for
  0.35 s, a polished frame (4 spp + fast OIDN) for the same view.  Requests are
  latest-wins.  While an F12 or material-preview render (or an export) holds the native engine
  lock the worker retries.  A viewport edit made while a final render runs (or
  while any export -- a final render's, or a material preview's brief export
  phase -- holds `engine._EXPORT_LOCK`, which keeps exports apart) is
  deferred, and
  the viewport refreshes by itself when the render ends (`engine._RedrawPump`,
  a `bpy.app.timers` callback that turns worker flags into `tag_redraw()` and
  a deferred export into `tag_update()`, so the export runs in `view_update`,
  never in `view_draw`, where Blender forbids datablock writes).
- **Camera view** (Numpad 0) renders the camera's own image at the render
  aspect and draws it into the camera border, found by projecting the camera's
  `view_frame` through the region (so camera zoom, pan, sensor fit and lens
  shift match Blender's overlays).  The local camera (`use_local_camera`) is
  honoured, and so is a final render's `camera_override` (F12 over a 3D View
  with a local camera renders that camera, as Cycles does; so does the
  `.RISEscene` export when run with such a 3D View as its context).

## Exporting a .RISEscene

**File > Export > RISE Scene** (`rise.export_risescene`) writes a native
RISE ASCII SCENE 7 file built by the SAME translation a render runs:

- The operator (File > Export > RISE Scene, or the button in the render
  settings) runs the export as a render pass of the active view layer
  (`bpy.ops.render.render(layer=...)` with the export armed), because only a
  `RenderEngine.render()` receives a RENDER-mode depsgraph (render modifier
  levels and visibility).  The export runs in the active layer's pass.
  Under `blender -b`, where Blender ignores `layer=` and would call the
  engine once per enabled view layer, the operator switches every OTHER
  layer's "Use for Rendering" off for the pass and back on after, so Blender
  makes one pass (a pass that still arrives while the export is armed returns
  at once, without a render); if the context's view layer has "Use for
  Rendering" off there (with no window, Blender's context picks such a
  layer), the first enabled layer is exported instead -- the first layer
  `blender -b -f` renders -- or, when none is enabled, the context's layer is
  switched on for the pass and back off after.  When a Render Result
  exists, the pass renders into a slot of its own named "RISE export" (made by
  the first export and reused after that, since Blender cannot remove a slot;
  never the active slot, nor a slot an F12 render went into -- a
  `render_pre` handler records it and renames a "RISE export" slot it lands
  in, so the mark survives undo and add-on reloads -- and then a further one
  is made; a Viewport Render (OpenGL) fires no handler, so one made INTO a
  "RISE export" slot can be overwritten by the next export), and
  the active slot is restored, so your last render is kept in its slot (but
  the compositor, which reads the scene's live render result, may then show
  the empty export pass until you re-render; and exporting a scene other than
  the one last rendered stores that scene's empty result in the last render's
  slot, leaving the render reachable only in the "RISE export" slot); compositing, the
  sequencer and Freestyle are off for it;
  settings are touched only if they differ and are restored afterwards.  When
  the scene's engine is not RISE, switching it for the pass has Blender's own
  side effects, which restoring the setting does not undo: Rendered viewports
  restart and Cycles' persistent data is freed (the export refuses rather
  than cancel running material previews, below).  It
  is refused while a render, a bake or a compositor job is running (a bake
  renders through the scene's own Render, and the compositor job writes into
  its result), and -- when the engine must be
  switched -- while material previews are rendering (switching the engine
  joins their threads; **Bake Procedural Materials**, which switches to
  Cycles, refuses then too, and also while a render, a bake or a compositor
  job runs: its bake goes through the same scene Render).  Disabling the
  add-on waits (up to 30 s in all) for viewport workers to finish their
  native calls -- a large scene's viewport build can hold the UI that long --
  and while a render, a
  material preview or a viewport worker is still inside the native bridge
  leaves the bridge library loaded (shutting it down under them would
  crash); disabling it while a RISE material preview renders can hang
  Blender (unregistering the engine joins the preview under the Python GIL,
  which the preview needs to finish).  Because it is a render pass,
  `render_pre` / `render_post` handlers of other add-ons see it.
- The bridge (`rise_blender_export_scene`, ABI v28) builds the job exactly as
  `rise_blender_render_scene_ex` does (`build_render_job`) with a
  `SceneTextRecorder` installed: every registration also records the chunk
  whose parser makes the same call, checked against that parser's own
  descriptor.  Meshes are written as `.risemesh` (positions, normals, UVs,
  per-corner indices, double-sided); textures, `.hair` files, VDB slice stacks
  and spectral curves are copied or written to `<stem>_assets/` and referenced
  by absolute path (a relative path in a scene resolves against the working
  directory and then `RISE_MEDIA_PATH`, never the scene file's folder).  The image output is a PNG in `rendered/` beside the scene.
- Each export REPLACES its `<stem>_assets/` folder together with the scene (scene and
  assets are staged, then swapped in, with rollback on failure), and only a
  folder carrying the export's `.rise_blender_export` marker is ever replaced:
  a folder of your own at that path makes the export refuse, as does one
  that another scene file with the same stem (`shot.RISEscene` and
  `shot.rise`) exported.  If a rollback cannot put the previous folder back
  (a file locked by another program), the error says where it is; it is never
  deleted.  A scene name that needs sanitising gets a short hash in its stem,
  so two such names practically never share a folder (a 32-bit hash).  A destination FOLDER whose path
  holds a tab, two spaces in a row, `#`, `{`, `}` or `/*` is refused (the
  scene text could not reference it), and on Windows so is any non-ASCII
  destination path (RISE's file readers open narrow paths through the ANSI
  code page).  A folder at `<stem>_assets.partial-<pid>` (the staging path)
  that the export did not make is never touched: the export refuses.  An
  asset whose name is a Windows device name (`CON`, `LPT1`, ...) gets a `_`
  prefix.
- Entity names are sanitised to what a scene token can hold; a rewritten name
  gets a `__rs` marker and a warning (expression text that names it is not
  rewritten).
- Reported as export warnings, because the scene language cannot carry them:
  named per-corner mesh attributes and per-corner shader directions / UV
  tangents; emission on a homogeneous medium; transparent film; SMS
  photon-seed / Levenberg-Marquardt settings; rasterizer settings a given
  rasterizer chunk has no parameter for (e.g. MLT's stability block);
  a render region (the export renders the full frame); renamed entities;
  and objects hidden from rays.  (An object's `material "none"` means no
  material in the render too, exactly as the exported `material none`
  reloads; a VDB volume's boundary box is a `null_boundary_material` that
  casts no shadow, so rays cross it into the medium and shadows are
  attenuated by the medium, not blocked by the box.)  Also reported: an angle that cannot be written as degrees that
  read back bit-exactly (the nearest value is written); an interior medium
  whose object is not in the export; the render's own warnings; and
  materials F12 would refuse until baked (**Bake Procedural Materials**) --
  the export does not refuse them, it writes their direct translation, so
  that one case differs from what F12 would do.
- `tests/BlenderBridgeExportTest.cpp` exports scenes covering every material
  model (hair included), every painter kind (uniform, PNG / JPEG / HDR / EXR /
  TIFF images, expression, blend, UV transform), every modifier, every camera
  type, interior and global homogeneous media, the world-ambient light and the
  every rasterizer kind the bridge offers (PT, BDPT, VCM, MLT and Auto, each
  Pel and spectral, plus the legacy pixelpel).  It loads each file with
  the CLI's loader and checks that the loaded job holds, by name, every
  entity the bridge registered in the job's eight enumerable managers
  (painters, scalar painters, materials, modifiers, geometries, objects,
  lights, shaders; media, cameras, shader ops and functions are checked only
  through the references that would fail the load, and cameras by chunk
  kind), and that it renders the bridge's image: over three
  bridge renders and two renders of the loaded export, the mean absolute
  difference (values clamped to [0, 2]) across the two groups must be at most
  1.25 x the mean difference within them.  Red controls pin the check's
  power: a deliberately wrong export (a negated UV rotation, a 25% brighter
  sun) measures 6.6-7.2x and about 10x (the ratios vary run to run; each must exceed 2) and must fail it.  It sees an error only in
  proportion to its effect on the image -- a light that contributes little
  (the test scene's key point light, a dim 60 W at five units next to the sun: 25% brighter measures about 0.95-1.05, printed by the test as `limit_key_power` every run) can be
  wrong by a few tens of percent and pass -- so a record whose effect is small
  wants a text check as well.  VDB volumes (`heterogeneous_medium` over a `box_geometry`) are
  not covered by any automated export test: the test binary is built without
  the bridge's OpenVDB support.

## Build

Build the native bridge after `bin/librise.a` exists:

```sh
make -C src/Blender/native
```

That produces `rise_blender_bridge.dylib` on macOS or `rise_blender_bridge.so` on Linux in `src/Blender/native/`.

On Windows (after building `build/VS2022/RISE.sln` in Release x64):

```powershell
cmake -S src/Blender/native -B src/Blender/native/_out -G "Visual Studio 17 2022" -A x64
cmake --build src/Blender/native/_out --config Release
```

That produces `src/Blender/native/rise_blender_bridge.dll`.

After a macOS / Xcode upgrade, rebuild the library CLEAN first
(`make -C build/make/rise clean && make -C build/make/rise -j8 all`).  The
build sets no deployment target, so objects compiled before and after the
upgrade carry different target triples (e.g. `arm64-apple-macosx26.0.0` vs
`27.2.0`); Xcode 27's `ar` then writes `bin/librise.a` as an **album** (a
container of per-triple archives, magic bytes `📚💿` instead of `!<arch>`),
and linking the bridge or any test fails with `ld: linking with album file,
but -target option was not specified`.  A clean rebuild gives every object
one triple and a normal archive.

The bridge Makefile includes OpenVDB (Blender's bundled copy, when present)
with `-isystem`: its headers use `[[assume]]`, a C++23 extension, which
would otherwise warn under `-std=c++17 -pedantic`.  That silences the
vendored headers only; the bridge's own code compiles with the inherited
`-Wall -pedantic`.

## Install In Blender

1. For active development, create a user add-on symlink that points directly at `src/Blender/addons/rise_renderer`. On macOS that user path is `~/Library/Application Support/Blender/<version>/scripts/addons/rise_renderer` (e.g. `5.3`); each Blender version has its own scripts directory.
2. Build the bridge in `src/Blender/native/`. When the add-on is loaded from the source tree, it auto-discovers `src/Blender/native/rise_blender_bridge.dylib` through its relative-path fallback.
3. For a packaged Blender app bundle, copying `src/Blender/addons/rise_renderer` into Blender's bundled `scripts/addons_core/rise_renderer` directory also works, but it is less convenient while iterating.
4. To install from a zip, package one with `python3 tools/package_blender_addon.py` (after building the bridge) and use Blender's Install from Disk. The zip carries the bridge in `rise_renderer/native/` and the licence notices of RISE's third-party code and of every library the bridge links in `rise_renderer/third_party_licenses/` (see `licenses/README.md`). The libraries themselves are not bundled: the bridge loads them from the absolute paths it was linked against, so the zip works only on machines with the same library layout (the script prints the paths).
5. Enable `RISE Render Engine` in Blender Preferences.
6. Open the add-on preferences and set `Bridge Library` only if auto-discovery does not find the bridge.
7. Choose `RISE` as the active render engine.

## Tests

- Native bridge: `tests/BlenderBridge*Test.cpp` and `tests/Blender*Test.cpp`
  run in `./run_all_tests.sh`.
- Add-on, plain Python (no Blender): `python3 src/Blender/addons/rise_renderer/test_<name>.py`
  for every `test_*.py` without `blender_runtime` in its name.
- Add-on, inside Blender: `blender -b --factory-startup --python-exit-code 1 --python <file>`
  for `test_*_blender_runtime.py` (`ui_panels`, `viewport`, `export`,
  `graph_walk`, `tangent`); `viewport` and `export` also need the native
  bridge built, and `tangent` the `bin/tests/BlenderShaderDirectionTest`
  binary (`make -C build/make/rise build-test/BlenderShaderDirectionTest`).

## Manual Validation Matrix

- Materials: opaque Principled sphere or cube, metallic plus roughness textures, emissive Principled material, transmission plus IOR glass, coated (Coat Weight/Tint/Roughness/IOR) plastic or clearcoat paint, subsurface (Subsurface Weight/Radius/Scale/IOR) skin or wax, direct image-driven bump/normal maps, and simultaneous base/coat normal maps with an alternate anisotropy direction.
- Hair curves: Blender `Curves` object with `Principled Hair BSDF` across melanin, absorption, and direct-tint modes (`hair_material` + staged `.hair` `hair_geometry`).
- Volumes: homogeneous world fog, homogeneous mesh interior medium, VDB smoke object, and `Principled Volume` with anisotropy plus emission.
- Thin film and dispersion: a dark thin-film dielectric sphere and a thin-film metal (interference hue changes with thickness), and dispersive Principled glass over an image-textured floor (coloured fringes, strongest under the Spectral integrators).
- Lights: `tools/blender_light_parity.py` (Cycles vs RISE, 20 gated cases at +/-0.5%, plus the sheared-panel divergence reported ungated).
- Shader-graph walks: `addons/rise_renderer/test_graph_walk_blender_runtime.py` (run inside Blender). Walks key nodes on `blender_compat.rna_key`, never Python `id()` or `is`: Blender returns a new wrapper per node access, so the old `id()`-keyed walks stopped short on some graph shapes. Fixing that (2026-11-14) changes what a few existing scenes do, always toward what the graph says: a material with unaccepted nodes hidden behind accepted ones now classifies as complex and is gated for a bake where it used to render with those nodes ignored; a Principled, Bump or image behind a long reroute / pass-through chain is now found; a hair material with unsupported nodes upstream now falls back to the default hair material.
- Integrators & settings: Pel and Spectral switches across `Path Tracing`, `BDPT`, `VCM`, and `Auto` (plus `[legacy]` `Pixel` / `MLT`), `Extended SMS` (`sms_extended`), path guiding on and off, adaptive sampling on and off, OIDN on and off, and stability controls that visibly clamp fireflies or shorten bounce chains.
- Bridge compatibility: load the add-on with a matching ABI v28 bridge build and with an intentionally stale bridge to confirm the ABI mismatch fails fast with a readable message.
- Visual comparison: compare RISE against Cycles on a small fixed fixture set for light directionality, roughness response, transmission, hair shading, and volume placement.
