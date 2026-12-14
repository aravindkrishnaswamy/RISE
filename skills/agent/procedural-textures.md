# Procedural Textures
> hook: Read before authoring any material or texture -- how a surface stops being a flat colour (wood, stone, marble, rust, brushed metal, cloth, worn paint), how roughness and other physical scalars VARY across a surface, and which painter chunk -- noise, expression, ramp, image -- to reach for.

On a bare build prompt, state a one-line design plan -- materials AND forms -- in the reply and proceed; do not ask about style.

## When a flat colour is the wrong answer

`uniformcolor_painter` has ZERO spatial variation.  It is correct for
small parts, for test scenes, and as an operand of something else.  It is
the WRONG answer for a hero surface, and a scene whose table top, wall,
floor, ground and props are each one flat colour is the single most
recognisable amateur-render signature -- the render reads as untextured
geometry, not as a room.

Reach for a spatially-varying painter whenever EITHER holds:

- **The request names a material with visible structure.**  wood, oak,
  walnut, plank, stone, granite, marble, concrete, brick, rust,
  corrosion, patina, wear, scuffs, grime, dirt, weathered, water, waves,
  clouds, fog, fabric, leather, hide, moss, lichen, hammered, brushed,
  pitted.  Every one of those words is a texture cue, and answering it
  with a flat colour ignores the request.
- **The surface is larger than a trinket.**  A table top, a floor, a
  wall, a ground plane, a large vessel body -- anything that occupies a
  meaningful fraction of the frame -- needs variation, even when the
  prompt did not ask for it.  Two painters and one extra chunk is a
  cheap edit; a flat hero surface is not recoverable by lighting.

RISE ships more than three dozen painter chunk kinds.
`read_schema {category:"painter"}` is a cheap one-line-per-kind listing of
all of them; the decision map below is the shortcut.

## Decision map: surface intent -> painter family

| Intent | Reach for | Notes |
|---|---|---|
| Wood grain, marble veins, mottled stone | `perlin3d_painter` or `turbulence3d_painter` | turbulence is the ridged/veiny one, perlin the smooth swell.  NEST them (below) for coarse-plus-fine grain. |
| Cracks, crazing, dried mud, cell walls | `worley3d_painter` with `output f2-f1` | `f2-f1` is ~0 on the cell BOUNDARIES. |
| Pebbles, aggregate, leather, hammered metal, wear patches | `worley3d_painter` with `output f1` | `f1` is 0 at cell CENTRES -- blobby cells. |
| Organic spots, stripes, labyrinths (hide, coral, lichen) | `reactiondiffusion3d_painter` | `feed` + `kill` select which pattern; keep `grid_size` and `iterations` modest, the setup is a real simulation. |
| Brushed metal, wood fibre, fur flow, scratch fields | `gabor3d_painter` | The only DIRECTIONAL noise -- `orientation` + `frequency`. |
| Clouds, foam, moss | `perlinworley3d_painter` | Billowy but clumpy. |
| Smoke, marbled paper, whorls | `curlnoise3d_painter` | Divergence-free -- filaments, not blobs. |
| Iridescence: soap film, beetle shell, oil slick | `ggx_material` with `fresnel_mode thinfilm` | The physical thin film.  `iridescent_painter` (a view-angle colour blend) is DEPRECATED -- it still works but a load warns. |
| Water surface | `gerstnerwave_painter` | Best as a `displaced_geometry` displacement (real waves) with the colour reading trough-vs-crest. |
| Break up the regularity of any of the above | `domainwarp3d_painter` | Noise whose input coordinates are themselves noise-displaced.  The cheapest way to stop fBm reading as "noise" -- and by itself the best marble. |
| Art-directed cells (mosaic, tile, terrazzo) | `voronoi2d_painter` / `voronoi3d_painter` | Each `gen` line seeds ONE cell with its OWN painter -- placed, not random. |
| Incandescent / flame / hot metal colour | `blackbody_painter` | A temperature in Kelvin beats a guessed RGB triple. |
| Combine, tint, or mask two of the above | `blend_painter`, `channel_painter` | See "Composition" below. |
| A pattern you can write as maths, in 3D | `expression_painter` (colour) / `scalar_painter { expression ... }` (physical scalar) | The texture-expression VM: one string over `u v P Po N fw fwo time`, with noise builtins.  **The default answer for anything the fixed painters cannot say**, and the only route to spatially-varying roughness that is not an adapter chain -- see "The expression VM" below. |
| A pattern over UV only, as maths | `expression_function2d` | The older UV-only evaluator (`u`, `v`, no noise builtins).  It remains valid for **UV-domain displacement** -- `displaced_geometry`'s `displacement` slot, `function2d_painter`, `composite_function2d_painter`, or the `scalar_painter { function2d ... }` bridge that feeds one of those -- and is the right answer when the field genuinely IS a function of texcoords.  It is no longer the ONLY route into displacement: since 2026-09-06 `displaced_geometry` also takes `height <a scalar_painter>`, evaluated as a 3D field (row below).  It does **not** drive the shading normal, even though the removed `bumpmap_modifier` (removed 2026-09-06; migrate an old scene with `tools/migrate_scenes_relief.py`) used to sample it for exactly that; do not point a normal-perturbation ask at it -- `relief_modifier` is the route. |
| Displace geometry with a **3D** field (and/or share one field between coarse shape and fine relief) | `displaced_geometry { height <scalar_painter> }` | Since 2026-09-06.  `height` takes an `IScalarPainter` evaluated as a FIELD at each vertex, so `expression`, `voronoi3d`, ramps and noise all drive displacement -- a 3D painter bound to `displacement` instead goes through a fake hit and is a **constant**.  Mutually exclusive with `displacement` (spelling both is a parse error).  **The pattern this exists for:** bind ONE `scalar_painter` to `displaced_geometry { height F  disp_scale S }` AND to `relief_modifier { height F }` on the same object -- coarse silhouette + fine normal relief from one field, so the grain follows the lumps.  **Author the field against `Po`, not `P`**: the mesh is baked before the geometry is bound to an object, so `P` and `Po` coincide there and a `P`-authored field will not follow the object's placement (while the relief half, which runs at hit time, would) -- the two would silently disagree once the object moves. |
| Turn a grey field into real colour (terrain bands, patina, rust-to-metal) | `ramp_painter` | Multi-stop colour ramp driven by any painter's channel.  The universal scalar -> colour remap; see "The composition boundary" below. |
| Drive a PHYSICAL SCALAR from any colour painter you already have | `scalar_painter { painter <name> channel <R\|G\|B\|A\|RGB> scale <s> bias <b> }` | The any-painter -> scalar bridge: binds ANY of the painter kinds above (a worley field, an image, an expression) to roughness / IOR / scattering (`channel RGB` produces a per-channel `PainterRGBScalarPainter`).  **Except a refractive `ior`**: a painter that reads the world position -- any 3-D field (worley3d, perlin3d, ...), `mapping_painter` in world / object / triplanar projection, or a wrapper over either -- is REFUSED there (DL-292: the index would be undefined inside the medium).  For `dielectric_material` / `perfectrefractor_material` write a graded index as a scalar `expression` of `P` alone instead; `rough_dielectric_material` accepts NO world-position `ior` at all (not even that expression) -- give it a constant, a spectral curve, or a UV / surface-driven painter.  GGX conductor `ior` / `extinction` and roughness are not affected. |
| Tilt or blend the SHADING NORMAL from scalar fields / normal maps | `relief_modifier { height <scalar_painter> }`, `modifier_stack`, `blended_modifier { modifier_a <a> modifier_b <b> weight <scalar> }` | Not a painter -- a **modifier**, bound on the object via `modifier <name>` (or per leaf on `mix_material`), not a material slot.  See "Adding relief" below. |
| Spatially mix multiple materials (e.g. wear mask, decals, transparency) | `mix_material { child <mat\|none> weight <scalar> [modifier <mod>] ... [passthrough weight <scalar>] }` | Bounded N-ary material mixer (weights sum <= 1; shortfall absorbs as `none`).  Also `diffuse_transmission_material { reflectance <p> transmittance <p> }` for thin two-sided diffuse reflection + transmission. |
| Retile, rotate, or reproject an existing painter without rebuilding it | `mapping_painter { source <name> projection uv\|world\|object\|triplanar scale rotate translate }` | Wraps ANY painter and transforms the DOMAIN it is evaluated at before delegating -- the general-purpose scale/rotate/offset tool.  `triplanar` is also how a UV-only painter (a `png_painter`, `checker_painter`, ...) gets projected onto UV-less geometry (an `sdf_geometry`, a heavily displaced mesh) via three axis-blended samples. |
| Scale / rotate / offset an image's UVs and keep its mip filtering | `uv_transform_painter { source <name> offset_u offset_v rotation scale_u scale_v }` | The Blender Mapping-node / glTF KHR_texture_transform UV affine (scale, then rotate -- degrees, positive turns the image clockwise -- then offset).  Unlike `mapping_painter projection uv` it transforms the texture footprint with the UV, so a tiled-up raster keeps correct mip selection instead of falling back to bilinear base. |
| Kill the visible repeat of a small tiling photo/scan (bark, plaster, rust, fabric) | `stochastic_tile_painter { source <name> tile_scale <n> mean <r g b> }` | Hex-tiles `source` with histogram-preserving blending (Heitz & Neyret 2018) -- one small photo covers an unbounded area with no grid repetition.  `mean` is AUTHOR-SUPPLIED (match the source's actual average value); there is no auto-estimation.  UV only -- wrap in `mapping_painter { projection triplanar }` for UV-less geometry. |
| Scatter discrete elements (rivets, leaves, scratches, stains, decals) that noise cannot produce | `scatter_painter { source <stamp> background <name> cell_scale stamp_scale jitter_position jitter_rotation jitter_scale probability }` | Texture-bombing: stamps `source` on a jittered lattice over `background`, alpha-gated (an RGBA cutout stamp shows background through its transparent pixels).  `stamp_scale * (1 + jitter_scale)` is capped at sqrt(2) -- the parser rejects an oversized stamp. |

`checker_painter`, `lines_painter` and `mandelbrot_painter` also exist and
are spatially varying, but they are deliberately synthetic: right for
test / reference surfaces and tiled floors, wrong when the ask is
material realism.

## 2D (UV) vs 3D (solid): pick the domain first

Every painter is one or the other, and the chunk name tells you:

- **3D / solid** (`perlin3d`, `turbulence3d`, `simplex3d`, `wavelet3d`,
  `worley3d`, `perlinworley3d`, `gabor3d`, `curlnoise3d`,
  `domainwarp3d`, `reactiondiffusion3d`, `sdf3d`, `voronoi3d`) is
  evaluated at the **WORLD-SPACE intersection point** -- with ONE
  historical exception: `voronoi3d_painter` has always sampled OBJECT
  space instead (an instanced/transformed object keeps the same cell
  pattern).  Its `space` field (P2.5, doc 88) makes that explicit;
  `space world` opts it into the same world-space convention as the
  rest of this family -- but flipping it RE-INTERPRETS every authored
  `gen`/border position against the other domain, since the same raw
  x/y/z you wrote for `object` space now gets read as a world
  coordinate, so treat a `space` change as a re-authoring pass on the
  generator coordinates, not a free toggle.  Needs no UVs,
  shows no seams, and looks like the object was CARVED OUT of the
  material.  **Default to these** for wood, stone, marble, metal.
  Two consequences of "world space":
  - Moving an object slides it through a fixed world field, so its
    pattern changes.  Usually a feature (no two props repeat); use
    `shift` when you need to re-register one.
  - `scale` is a per-axis FREQUENCY on the world coordinate, so it is
    tied to your scene's units, not to the object's size.  Unequal
    components stretch the pattern along an axis -- that is how you get
    grain or banding instead of blobs.
- **2D / UV** (`perlin2d`, `checker`, `lines`, `mandelbrot`,
  `voronoi2d`, `gerstnerwave`, `expression_function2d`, the
  `polynomial_/composite_function2d` painters, and every image loader:
  `png_painter` / `jpg_painter` / `hdr_painter` / `exr_painter` /
  `tiff_painter`) is evaluated at the surface UV.  Right when the
  pattern genuinely belongs to the SURFACE -- a label, a decal, a woven
  cloth, a wave field on a water plane, anything authored against a UV
  layout.  It stretches with UV distortion and can show seams.

`expression_painter` and `scalar_painter { expression ... }` are **3D**:
their bodies see `P` (world position) and `Po` (object position) as well
as `u`, `v`.  `expression_function2d` is **2D** and sees only `u`, `v` --
that is the whole difference between the two expression surfaces, and
getting it backwards is the trap below.

## The expression VM -- one string instead of a painter graph

`expression_painter` (colour pipe) and `scalar_painter { expression ... }`
(physical-scalar pipe) run the same little language.  Reach for it the
moment the fixed painters cannot say the thing you mean -- a contrast
curve, a threshold, a mix of two noises, a scalar that varies -- because
it costs ONE chunk instead of a graph of them.

The body sees `u`, `v`, `P` (world position, a `vec3`), `Po` (object
position), `N` (shading normal), `fw` (world-space filter-width
estimate; real on PRIMARY hits against EVERY geometry -- analytic
primitives, SDFs, boxes, disks, planes and meshes alike, since
docs/TEXTURE_FOOTPRINT_ANALYTIC_DESIGN.md, 2026-09-06; it was
mesh-only before that -- and 0.0, an honest "point sample", on
secondary bounces, because no ray carries screen-space differentials
after a scatter; on a SCALED instance `fw` is world-space, not
object-space, since the same arc), `fwo` (that SAME footprint measured
in `Po`'s object space, 2026-09-06 -- the hit carries both widths
because the object->world scale is a per-instance runtime fact), and
`time`.  `fbm`/`turbulence`/`ridged` use `fw` automatically to fade out
octaves the sample footprint can't resolve, cutting shimmer on
distant/grazing procedural surfaces.  Domain scaling is handled for
you (2026-09-06): the compiler differentiates each noise call's
position argument with respect to `P` and rescales `fw` into that
argument's own domain, so `fbm(P*40, ...)` fades at `40*fw` and you
never divide `fw` by hand.  **`Po` domains fade too** (2026-09-06): the same pass differentiates
the argument with respect to `Po` as well, and the call is filtered at
`scale_P*fw + scale_Po*fwo`, so the widely-used `fbm(Po*k, ...)` idiom
(Hair/variety_gallery, Hair/dandelion_clock,
GeometrySignals/weathered_reliquary) fades at `k*fwo` -- the same
octave `fbm(P*k/s, ...)` reaches on an object with `scale s`.  Write
the domain in whichever frame you mean; neither needs a hand-divided
width.  It resolves anything affine in `P` and/or `Po`
(including a scale carried through a `param` or `def`); a domain warp
keeps its affine part's scale, and an argument with no provable
relation to either position (one built from `u`/`v`) simply gets the
unscaled `fw`.  A body that mixes the two frames in one argument is
filtered at the CONSERVATIVE sum of the two terms (the triangle
inequality -- it can over-filter by up to 2x where they would have
cancelled, never under-filter).  `fwo` is non-zero on exactly the hits
`fw` is (they are stamped from the same footprint, a CSG composite
included), so a `Po` body loses its fade only where a `P` body would
lose its own.  Builtins: `perlin`, `fbm(p, octaves, gain,
lacunarity)`, `turbulence`, `ridged`, `worley_f1/f2/f2f1/id(p, jitter)`,
`cellhash(s)` (exactly ONE scalar argument, returns a stable 0..1 hash; a vec3 or three scalars is an error -- for a 3D cell, fold the id into one scalar, e.g. `cellhash(floor(P.x) + 31 * floor(P.y) + 947 * floor(P.z))`), `ramp(t, pos0,val0, ...)`, plus `mix/clamp/smoothstep/step/
select/pow/abs/floor/frac/min/max/sin/cos/...` and the vec3 ops
`vec3()`, `.x/.y/.z`, `dot`, `cross`, `length`, `normalize`.

The `osl_` builtins are Cycles' / OSL's own definitions, there so a
Blender material translates to the same pattern: `osl_snoise(p, w, dims)`;
`osl_fractal(p, w, dims, type, detail, roughness, lacunarity, offset, gain,
normalize)`; the Noise Texture node's `osl_noise_texture(...)` (Fac) and
`osl_noise_texture_color(...)` (Color); the White Noise node's
`osl_white_noise(p, w, dims)` and `osl_white_noise_color(p, w, dims)`;
the Voronoi Texture node's five outputs, `osl_voronoi_distance`,
`osl_voronoi_color`, `osl_voronoi_position`, `osl_voronoi_w` and
`osl_voronoi_radius`, each `(p, w, dims, feature, metric, scale, detail,
roughness, lacunarity, smoothness, exponent, randomness, normalize)` with
the coordinate passed BEFORE the Scale; the RGB/HSV/HSL colour conversions
`osl_rgb2hsv(c)`, `osl_hsv2rgb(c)`, `osl_rgb2hsl(c)` and `osl_hsl2rgb(c)`;
and the Mix Color node's 19 blend modes `osl_mix_color(mode, t, a, b,
clamp_factor, clamp_result)`; Safe Math / Vector Math / Clamp / Map Range
(`osl_math(op, a, b, c)`, `osl_vmath_scalar(op, a, b)`,
`osl_vmath(op, a, b, c, scale)`, `osl_clamp(type, v, mn, mx)`,
`osl_map_range(type, clamp, v, fmin, fmax, tmin, tmax, steps)`,
`osl_vmap_range(...)`); componentwise vec3 ops and rotations
(`osl_vmin`, `osl_vmax`, `osl_vabs`, `osl_vfloor`, `osl_vfract`,
`osl_vpow`, `osl_vclamp`, `osl_rotate(v, axis, angle)`,
`osl_vector_rotate(type, invert, v, center, axis, angle, euler)`); and
live space transforms (`osl_to_object_point/vector/normal`,
`osl_to_world_point/vector/normal`, `osl_to_camera_point/vector/normal`,
`osl_camera_to_world_point/vector/normal`, reading the hit's object
matrices and the live scene camera without baking camera matrices as
constants); Gradient and Brick patterns (`osl_gradient(p, type)`,
`osl_brick(p, mortar_size, mortar_smooth, bias, brick_width, row_height,
offset_amount, offset_freq, squash_amount, squash_freq)` returning
`vec3(tint, mortar_fac, 0)`); scene ambient occlusion
(`osl_ao(dist, samples, normal, flags)` — physically based, works in all
integrators); surface normals (`osl_true_normal()`, `osl_shading_normal()`);
painter sampling (`sample(name)`, `sample_alpha(name)`, `sample_scalar(name)`,
`sample_uv(name, u, v)`, `sample_uv_alpha(name, u, v)`); and PT-only
non-physical view/ray shading signals (`osl_layer_weight(blend, normal, flags)`,
`osl_fresnel(ior, normal, has_normal)`, `osl_is_camera_ray()`, `osl_backfacing()` — contained to
Path Tracing and refused by BDPT/VCM/MLT, routed to PT by `auto_rasterizer`).
Per-object Object Info values (`osl_object_color()`, `osl_object_alpha()`,
`osl_object_index()`, `osl_object_random()`, `osl_particle_random()`) are
authored on `standard_object` (`object_color r g b a`, `object_index`,
`object_random`, `particle_random`; all-zero when absent).  Named mesh
attributes (`mesh_attr3("name")`, `mesh_attr_alpha("name")`) are NOT
`.RISEscene`-authorable yet (they read neutral defaults unless populated via
`TriangleMeshGeometryIndexed::AddNamedCornerAttribute`, e.g. by the Blender
bridge).  `dims`, `type`, `feature`, `metric`,
`normalize`, `mode`, `op`, `clamp`, `clamp_factor`, `clamp_result`,
`invert`, `samples`, `flags`, `has_normal`, `offset_freq`, and `squash_freq` are integer
literals (full list: `src/Library/Painters/ExpressionOslBuiltins.h`).  For hand-authored cells
RISE's own `worley_*` (3D, Euclidean, one octave) usually suffice; the
`osl_voronoi_` ones are there to match Blender, and their cost grows fast
with dimension and detail (a 3D F1 at detail 0 is about 250 ns, 4D Smooth
F1 at detail 15 about 150 us; `src/Library/Utilities/OslVoronoi.h`).
None of the `osl_` noise or Voronoi builtins fade octaves by footprint, so for hand-authored
noise prefer `fbm`/`turbulence`/`ridged`, which do.  White noise hashes
the coordinate's exact float bits, so any one-ulp change gives an
unrelated value, and a coordinate that is not exactly representable in
float may round to a different float than Cycles computed: feed it integer
or cell ids (or use `cellhash`, RISE's own hash) when you want a stable
per-cell value.

The body also sees `curv`/`curvR` (surface curvature at the hit: positive
convex, negative concave, 0 flat) plus FIVE ARG-TAKING geometry-signal
builtins -- `occlusion(r)`, `convexity(r)`, `thickness(r)`, `proximity(r)`
and `interior(r)` -- for geometry-driven wear and grime masks.  The first
three ask the hit geometry about ITSELF and take a radius that is a
FRACTION of that object's own size; the last two ask about the rest of the
scene and take a WORLD LENGTH.  `read_skill
{name:"materials-and-media-basics"}`'s patina section has the sign
convention and a full worked, execution-validated example.

`occlusion(r)` and `convexity(r)` **partition one question** -- how open
is the surface at scale `r`, measured against what a FLAT surface would
read -- with occlusion reporting how much less open than flat, and
convexity how much more.  Neither is ever a residual of the other.  So:

- `1 - occlusion(r)` is a **crevice** mask that is 0 on flat surfaces
  **and on every convex edge**.  It needs no thresholding to keep it off
  the arrises; write it raw.
- `convexity(r)` is an **edge-wear** mask whose numbers mean the same
  thing on every object: **0.5 is a 90-degree arris, 0.75 is a
  three-face corner**, on a 3 mm nail and a 30 m wall alike.  Threshold
  it with confidence -- `smoothstep(0.35, 0.65, convexity(0.02))` picks
  arrises anywhere.
- `r` is a FRACTION of the object's bounding-box diagonal, not a world
  length, so `convexity(0.02)` means "the 2 %-of-the-object edges".
- They are measured differently, which shows up in two places.
  `occlusion` traces rays, so it sees NARROW APERTURES -- a crack, a slot,
  a fold -- and it is the more expensive of the two by roughly 3x.
  `convexity` samples the query ball, so it also registers smooth bulges
  (a bead reads convex; a purely directional measure would call it flat).
  On edges, creases and corners they agree exactly.

### `proximity(r)` and `interior(r)` -- the two cross-object signals

`occlusion`, `convexity` and `thickness` all ask the hit geometry about
**itself**, so none of them can see a second object.  These two look at
the rest of the scene: `proximity(r)` measures how CLOSE the nearest other
surface is, `interior(r)` how DEEP inside another object this point lies.
Together they cover the signed distance without a sign convention to
remember.  `proximity(r)` returns the distance from
the hit to the nearest surface of any **other** object, remapped to
**1 = touching, 0 = nothing within `r`**, neutral **0**.  It is the
quantity contact grime actually is -- dirt where a nail rests on a plank,
dust where a wall meets a floor -- and the analogue is Unreal's
`DistanceToNearestSurface`, not an AO baker.

- **Its `r` is a WORLD LENGTH**, unlike the other three, whose `r` is a
  fraction of the hit object's own size.  `proximity(0.002)` is **two
  millimetres**, on a nail or on a cathedral.  Set that world length from
  the gap you actually measured, not from taste: a fraction of the
  RECEIVER cannot describe how far away a NEIGHBOUR is, which is why the
  unit differs.  A literal `r <= 0` is a compile error naming the unit.
- **Reach for it instead of a wider `occlusion(r)`, always.**  A thin
  object lying on a plane subtends only grazing directions, where a
  cosine-weighted hemisphere's weight goes to zero, so `1 - occlusion(r)`
  reads a 2-10 pixel smudge there rather than a seam (measured: 0.65 at
  1 px beside a nail, 0.96 at 4 px).  A distance has no such blind spot.
- **It drives colour and roughness, NOT relief.**  `relief_modifier`
  holds the signal channel fixed across its four taps by design, so a
  `proximity`-driven height expression has zero gradient and displaces
  nothing.
- **Emissive objects never count.**  A `rect_light` panel parked two
  millimetres off a wall must not paint grime on it -- so any object
  whose material emits is skipped, and a *decorative* emitter (a lava
  pool, a glowing rune) will not collect contact dirt either.
- `casts_shadows FALSE` does **not** exempt a neighbour (this is geometry
  presence, not light visibility); two instanced copies of one geometry
  DO count against each other; a point inside another object reads 1
  (interpenetration is contact).
- It works on **every receiver**, including ones with no signal provider
  at all (a `box_geometry`, an infinite plane).  What varies is which
  NEIGHBOURS can answer: the analytic primitives (including
  `ellipsoid_geometry`, which solves exact Euclidean surface distance) and
  INDEXED TRIANGLE MESHES are exact, `sdf_geometry` and non-uniformly
  scaled objects are UPPER bounds on distance (so the signal may
  under-paint a seam and can never paint one that is not there), CSG
  composites answer too (a `union` reports the nearer operand; an
  `intersection` or `subtraction` brackets the composed field), and RAW
  (non-indexed) meshes, patches, hair, heightfield-mode SDFs and an
  intersection or subtraction with a SHEET operand contribute nothing and
  say so once per refusing object in the log.
- **An anisotropically scaled object (`standard_object.scale`) needs a
  bigger radius than you mean** -- non-uniform `scale` uses a conservative
  `min|scale|` bound (`ellipsoid_geometry` itself is exact), so against a
  4:1 `scale` ask for roughly 4x the world length you want (or author an
  `ellipsoid_geometry` directly).  The failure is silent: an unpainted
  seam, never a wrong one.

Worked example -- the contact seam under a nail lying on a board, which is
the composition `plank_closeup.RISEscene` ships.  The nail rests on its
buried tip, not along its length: measured with this signal, the
head rim comes close but does not quite touch, clearing the board by only
**0.146 mm**, the shank's underside lifts to
**3.51 mm** at the head end and **1.31 mm** mid-way, and the last ~9.5 mm
is buried up to **0.55 mm**.  `proximity(0.002)` -- a 2 mm world radius --
is what draws all three at once: near-saturated under the rim (**0.93**)
and fully saturated along the buried
tip, **0.35** at mid-shank, and exactly **0** at the head end where the
gap is 3.5 mm.  That fade along the lifting shank is the whole point; an
AO reads the nail's shadow as contact for its entire length.

Note the two things the body does with the raw signal, both of which
matter more than the signal itself.  It **breaks it up** with an
anisotropic `fbm`, because a seam that follows the geometry exactly at
full strength is a decal -- and it centres that multiplier on **0.85**,
not on the 0.45 the arithmetic looks like, because `fbm` here is SIGNED
and zero-mean (see the remap rule above).  And its weight is **large**
(0.85 against the board's own 0.62 crevice dirt), because the seam pixels
start low in the field and the ramp's dark stops are what a rare event has
to reach; probe where your seam pixels actually START before choosing it.

```rise
RISE ASCII SCENE 7

uniformcolor_painter
{
	name	pnt_sky
	color	0.55 0.58 0.62
}

standard_shader
{
	name		global
	shaderop	DefaultPathTracing
}

pathtracing_pel_rasterizer
{
	samples					16
	pixel_filter			box
	oidn_denoise			FALSE
	radiance_map			pnt_sky
	radiance_background		TRUE
}

film
{
	width	128
	height	128
}

pinhole_camera
{
	location	0.10 0.075 0.11
	lookat		0.02 -0.004 0
	up			0 1 0
	fov			38.0
}

# THE BOARD's field.  `crev` is the self signal (dirt in its own hollows);
# `contact` is the cross-object one.  Both are used RAW -- a threshold on
# either throws away the fade that distinguishes a measured seam from a
# painted line.
expression_painter
{
	name		expr_board
	param		dirt 0.55 min 0.0 max 1.0 step 0.05 label "Crevice dirt"
	param		grime 0.85 min 0.0 max 1.5 step 0.05 label "Contact grime"
	seed		3.0
	def			wood fbm(vec3(P.x*22.0, P.y*260.0, P.z*260.0) + vec3(seed, 2.0, 5.0), 4, 0.5, 2.0)
	def			crev clamp(1.0 - occlusion(0.03), 0, 1)

	# 2 mm, a WORLD length, set from the measured gap under the nail.
	def			contact proximity(0.002)
	# Breakup, centred on 0.85: `fbm` is signed and zero-mean, so a
	# multiplier written `0.45 + 1.35*cgb` would average 0.45, not 0.9.
	def			cgb fbm(vec3(P.x*300.0, P.y*900.0, P.z*900.0) + vec3(seed*2.7, 13.0, 6.0), 3, 0.5, 2.0)
	def			cg clamp(contact*(0.85 + 1.5*cgb), 0, 1)

	expr		clamp(0.30 + 0.9*wood + dirt*crev + grime*cg, 0, 1)
}

ramp_painter
{
	name			ramp_board
	input			expr_board
	channel			R
	interpolation	smooth
	stop			0.00  0.58 0.37 0.19
	stop			0.55  0.42 0.24 0.10
	stop			0.86  0.15 0.064 0.022
	stop			1.00  0.048 0.021 0.009
	color_space		Rec709RGB_Linear
}

# CONSUMER 2 -- roughness.  The grime needs its OWN additive bridge: the
# wood bridge below has a negative scale (its dark end is the smooth,
# dense end), and grime must read ROUGHER, not smoother.  One bridge
# cannot give one field two signs.
scalar_painter
{
	name		sp_wood_rough
	painter		expr_board
	channel		R
	scale		-0.19
	bias		0.52
}

scalar_painter
{
	name		sp_contact_rough
	param		grime_rough 0.14 min 0.0 max 0.4 step 0.01 label "Contact-grime roughening"
	seed		3.0
	def			cgb fbm(vec3(P.x*300.0, P.y*900.0, P.z*900.0) + vec3(seed*2.7, 13.0, 6.0), 3, 0.5, 2.0)
	expression	grime_rough*clamp(proximity(0.002)*(0.85 + 1.5*cgb), 0, 1)
}

scalar_painter
{
	name		sp_board_rough
	add			sp_wood_rough sp_contact_rough
	weight_a	1.0
	weight_b	1.0
}

uniformcolor_painter
{
	name	pnt_spec
	color	0.30 0.28 0.25
}

ggx_material
{
	name		mat_board
	rd			ramp_board
	rs			pnt_spec
	alphax		sp_board_rough
	alphay		sp_board_rough
	ior			1.50
	extinction	0.0
}

uniformcolor_painter
{
	name	pnt_iron
	color	0.20 0.12 0.07
}

lambertian_material
{
	name		mat_iron
	reflectance	pnt_iron
}

# The board -- an sdf_geometry, not a box, because `occlusion()` returns
# its neutral 1 on every analytic primitive.  `proximity()` would work on
# a box; the SELF signal beside it would not.
sdf_geometry
{
	name		geo_board
	part		roundbox union 0    0 0 0    0 0 0    1 1 1    0.10 0.008 0.05    0.0015
	maxsteps	192
}

standard_object
{
	name		obj_board
	geometry	geo_board
	material	mat_board
	position	0 -0.008 0
}

# The nail: a tapered shank whose head disc is thicker than it is, so the
# body rests on its buried tip -- the head rim comes close but does not
# quite touch -- and LIFTS in between: the
# geometry that makes the fade visible.
sdf_geometry
{
	name		geo_nail
	part		roundcone union 0     0 0 0            0 0 -96     1 1 1    0.0040 0.00098 0.0676  0
	part		cylinder  smin 0.0013 -0.0021 0.00022 0   5 0 -92    1 1 1    0.0075 0.0017 0       0
	maxsteps	192
}

standard_object
{
	name		obj_nail
	geometry	geo_nail
	material	mat_iron
	position	-0.030 0.00748 -0.012
	orientation	0 24 0
}

rect_light
{
	name		key
	center		0.06 0.20 -0.16
	size		0.10 0.08
	facing		-0.06 -0.20 0.16
	color		1.00 0.96 0.90
	exitance	160
}
```

#### `interior(r)` -- the signed half

`proximity(r)` is unsigned: a point INSIDE another object reads 1, the
same as a point touching it from outside, and it cannot tell you HOW FAR
in.  `interior(r)` is the other half -- **0 = inside no neighbour, 1 = at
least `r` deep inside one**, neutral **0**, `r` a WORLD LENGTH and
mandatory.  Reach for it when what you want to paint is BURIAL rather than
contact: the wet flank of a stone below a waterline, the sunk part of a
post in soil, the darkened band of a bead pressed into resin.

Three things decide whether it is the right tool, and the first is the one
that will surprise you:

- **It measures distance to the NEAREST surface of the containing solid, not
  depth below its top.**  So a THIN neighbour saturates in its MIDDLE and
  reads LESS near both of its faces: in a pool 4 cm deep, a point 2 cm down
  is 2 cm from the surface AND 2 cm from the floor, and a point 3 cm down is
  only 1 cm from the floor -- it reads *less* buried than the one above it.
  If you want a clean depth ramp under one face, the neighbour has to be DEEP
  compared with `r` in every other direction, which is why the pool in the
  fence below is 60 cm deep for a 2 cm radius.
- **Only the SOLID families contribute to it.**  A sphere, box, capped
  cylinder, torus, ellipsoid, `sdf_geometry`, a closed 2-manifold
  indexed / glTF / PLY / displaced triangle mesh, or a CSG composite of
  solids can say whether a point is inside; every SHEET -- a plane, a
  disk, an OPEN cylinder, an OPEN (non-watertight) triangle mesh (or raw
  non-indexed mesh), a patch, hair -- cannot, and contributes 0 silently.
  So a receiver buried inside an open or non-watertight mesh neighbour
  reads `interior` 0 while `proximity` still reads its honest distance to
  the nearest triangle, whereas closed watertight indexed/glTF/PLY/displaced
  meshes DO report signed `interior(r)`.
- **The buried surface has to be VISIBLE for the paint to matter.**  A
  point inside an opaque neighbour is behind that neighbour's surface, so
  the camera cannot see it.  The signal earns its keep where the neighbour
  TRANSMITS -- water, resin, glass -- or where the composition will later
  move one of the two apart.  The fence below is the first case.

The fixture: a stone sphere of radius 4 cm sitting in a DEEP pool (60 cm,
so the floor and the sides are never the nearest face over the stone) whose
surface is at y = 0.03, with the stone's centre at y = 0.02 -- so the stone
straddles the waterline, its top 3 cm in air and its lowest point 5 cm
under.  With `r` = 2 cm the closed forms are: exactly **0** at the
waterline, exactly **0.5** one centimetre under it, and saturated at
**1** everywhere 2 cm or more below -- a clean wet line at the depth you
asked for rather than at a hand-placed height, and 0 on the cap in air.

```rise
RISE ASCII SCENE 7

uniformcolor_painter
{
	name	pnt_sky
	color	0.55 0.58 0.62
}

standard_shader
{
	name		global
	shaderop	DefaultPathTracing
}

pathtracing_pel_rasterizer
{
	samples					16
	pixel_filter			box
	oidn_denoise			FALSE
	radiance_map			pnt_sky
	radiance_background		TRUE
}

film
{
	width	128
	height	128
}

pinhole_camera
{
	location	0.16 0.09 0.20
	lookat		0 0.005 0
	up			0 1 0
	fov			40.0
}

# THE STONE's field.  `buried` is interior(): 0 at the waterline, 0.5 one
# centimetre under it, and saturated at 1 from 2 cm down -- because the pool
# is deep enough that its SURFACE is the nearest face over the whole stone.
# Used RAW apart from a noise breakup -- a threshold would replace the
# measured depth with a painted line, which is the one thing this signal
# exists to avoid.
expression_painter
{
	name		expr_stone
	param		damp 0.85 min 0.0 max 1.0 step 0.05 label "Wet darkening"
	seed		5.0
	def			grain fbm(vec3(P.x*140.0, P.y*140.0, P.z*140.0) + vec3(seed, 4.0, 9.0), 4, 0.5, 2.0)

	# 2 cm, a WORLD length: the depth at which the darkening saturates.
	def			buried interior(0.02)
	# Breakup, centred on 0.85 -- `fbm` is signed and zero-mean, so a
	# multiplier written `0.45 + 1.5*wb` would average 0.45, not 0.9.
	def			wb fbm(vec3(P.x*520.0, P.y*520.0, P.z*520.0) + vec3(seed*3.1, 17.0, 2.0), 3, 0.5, 2.0)
	def			wet clamp(buried*(0.85 + 1.5*wb), 0, 1)

	expr		clamp(0.70 + 0.55*grain - damp*wet, 0, 1)
}

ramp_painter
{
	name			ramp_stone
	input			expr_stone
	channel			R
	interpolation	smooth
	stop			0.00  0.055 0.050 0.046
	stop			0.45  0.26  0.245 0.225
	stop			1.00  0.70  0.67  0.62
	color_space		Rec709RGB_Linear
}

lambertian_material
{
	name		mat_stone
	reflectance	ramp_stone
}

sphere_geometry
{
	name	geo_stone
	radius	0.04
}

standard_object
{
	name		obj_stone
	geometry	geo_stone
	material	mat_stone
	position	0 0.02 0
}

# THE POOL -- a dielectric box, so the buried flank is actually visible.
# It is an ordinary world-visible, non-emissive object, which is all the
# query asks of a neighbour.
dielectric_material
{
	name		mat_water
	tau			0.97
	ior			1.33
	scattering	1000000
}

# 60 cm DEEP, so that over the stone the nearest face of this box is always
# the SURFACE -- see the note above about what `interior` actually measures.
# A shallow pool would saturate at mid-water and read LESS at the stone's
# lowest point, which is the opposite of a wet line.
box_geometry
{
	name	geo_water
	width	0.30
	height	0.60
	depth	0.30
}

standard_object
{
	name		obj_water
	geometry	geo_water
	material	mat_water
	position	0 -0.27 0
}

uniformcolor_painter
{
	name	pnt_bed
	color	0.34 0.30 0.25
}

lambertian_material
{
	name		mat_bed
	reflectance	pnt_bed
}

box_geometry
{
	name	geo_bed
	width	0.40
	height	0.04
	depth	0.40
}

standard_object
{
	name		obj_bed
	geometry	geo_bed
	material	mat_bed
	position	0 -0.59 0
}

rect_light
{
	name		key
	center		0.10 0.26 -0.14
	size		0.12 0.10
	facing		-0.10 -0.26 0.14
	color		1.00 0.96 0.90
	exitance	220
}
```

Three authoring rules, and the first is a contract, not a style note:

1. **Every art-directable number goes in a `param` with a range, never a
   literal in the body.**  `param ring_scale 4.0 min 0.5 max 20 step 0.1
   label "Ring density"` -- the compiler ignores the metadata and the
   property panel turns it into a slider, so a human retunes your texture
   by scrubbing a named knob and never reads the expression.  A body full
   of bare constants is not editable by anyone but you.
2. **Use `def` for stages, not for constants.**  `def` is a let-binding
   evaluated in order (`def warp ...`, `def grain ...`, `def wear ...`);
   naming the stages is what makes a long body readable, and each def is
   its own editable row in the inspector.  (Evaluated-stage previews --
   seeing the actual noise field each `def` produces, not just its text --
   are Phase-2 P5.3, not shipped yet.)
3. **`seed` is a free per-instance knob.**  It is auto-registered as a
   named scalar constant, so `perlin(P + vec3(seed*17, seed*31, seed*13))`
   gives two objects sharing one painter chunk different noise -- change
   one number, not the body.

Domain warping needs no builtin -- it is composition:
`fbm(P + amp*vec3(fbm(P+o1,4,0.5,2), fbm(P+o2,4,0.5,2), fbm(P+o3,4,0.5,2)), 4, 0.5, 2)`.

**Raw `fbm`/`perlin` do NOT span [0,1]** (roughly -0.4 .. 0.4 measured),
so remap before you mix: `clamp(n*contrast + 0.5, 0, 1)`.  An unclamped
`mix(lo, hi, fbm(...))` extrapolates past both ends -- which for a
roughness slot can walk toward zero and silently turn your surface into a
mirror.

### The composition boundary: field in the expression, colour in the ramp

Expressions compute scalar **fields**.  Colour decisions belong in
`ramp_painter`, which takes a `input <painter>` + `channel`, `>= 2`
`stop <pos> <r> <g> <b>` lines and an `interpolation
linear|constant|smooth`.  Keep to that split and the thing a human most
wants to tweak -- the colours -- always has a stop list to edit and never
requires touching expression text.  Recipe 3 below is the worked form.

## Recipe 1 -- wood grain on a table top

Two things make this read as wood rather than as noise: `scale` is
ANISOTROPIC (high across the plank, low along it, so the grain runs
lengthwise), and the painters are NESTED -- a fine-fibre `perlin3d` is
itself the `colora` of a coarse-ring `perlin3d`, which is how real timber
looks (broad rings modulating fine fibre).  Bind the result to the
material's colour slot like any other painter.

```rise
RISE ASCII SCENE 7

uniformcolor_painter
{
	name	pnt_sky
	color	0.42 0.47 0.55
}

standard_shader
{
	name		global
	shaderop	DefaultPathTracing
}

pathtracing_pel_rasterizer
{
	samples					16
	pixel_filter			box
	oidn_denoise			FALSE
	radiance_map			pnt_sky
	radiance_background		TRUE
}

film
{
	width	128
	height	128
}

pinhole_camera
{
	location	0 1.7 2.1
	lookat		0 0.2 0
	up			0 1 0
	fov			48.0
}

# Three tones, widest-apart first: the noise only ever lands in the
# MIDDLE of the colora..colorb interval, so the endpoints must be
# further apart than the look you want (see "What these painters
# cannot do").
uniformcolor_painter
{
	name	pnt_oak_pale
	color	0.50 0.29 0.12
}

uniformcolor_painter
{
	name	pnt_oak_mid
	color	0.24 0.12 0.045
}

uniformcolor_painter
{
	name	pnt_oak_dark
	color	0.055 0.022 0.009
}

# Fine fibre: very high frequency ACROSS the plank (x), low ALONG it (z).
perlin3d_painter
{
	name		pnt_fibre
	colora		pnt_oak_pale
	colorb		pnt_oak_mid
	octaves		3
	persistence	0.5
	scale		90 8 2.0
}

# Coarse rings, NESTED: the fibre painter is this one's colora, so the
# broad growth rings modulate the fine fibre instead of replacing it.
perlin3d_painter
{
	name		pnt_grain
	colora		pnt_fibre
	colorb		pnt_oak_dark
	octaves		4
	persistence	0.72
	scale		9 1 0.45
}

# The grain painter binds to base_color exactly like a flat painter would.
pbr_metallic_roughness_material
{
	name		mat_wood
	base_color	pnt_grain
	metallic	0.0
	roughness	0.3
}

uniformcolor_painter
{
	name	pnt_floor
	color	0.3 0.3 0.32
}

lambertian_material
{
	name		mat_floor
	reflectance	pnt_floor
}

box_geometry
{
	name	top
	width	2.6
	height	0.13
	depth	1.5
}

standard_object
{
	name		obj_top
	geometry	top
	material	mat_wood
	position	0 0.2 0
}

infiniteplane_geometry
{
	name	floor
	xtile	1.0
	ytile	1.0
}

standard_object
{
	name		obj_floor
	geometry	floor
	material	mat_floor
	position	0 -0.5 0
	orientation	-90 0 0
}

directional_light
{
	name		key
	power		2.7
	color		1.0 0.911 0.748
	direction	0.35 0.72 0.6
}
```

## THE ISCALARPAINTER TRAP -- colour slots and physical-scalar slots are different pipes

This is the one mistake that will stop a procedural material from
deriving at all, and `read_schema` alone will not warn you: **every
painter-taking parameter reports the same `references:["painter"]`,
whether it wants a COLOUR painter or a PHYSICAL SCALAR.**  Read the
parameter's `description` -- the scalar ones say so -- or use this rule:

- **COLOUR slots take an `IPainter` chunk** -- any of the painter kinds
  above (more than three dozen; see `read_schema {category:"painter"}` for
  the live count).  `reflectance`, `base_color`, `rd`, `rs`, `ref`,
  `emissive`, `colora`/`colorb`/`mask`, a rasterizer `radiance_map`.
  These go through colourspace conversion and, in the spectral
  renderers, Jakob-Hanika spectral uplift.
- **PHYSICAL-SCALAR slots take a `scalar_painter` name, or an inline
  number** -- and nothing else.  `roughness`, `alpha`, `alphax`,
  `alphay`, `facets`, `ior`, `extinction`, `tau` (on `dielectric_material`;
  `translucent_material.tau` is a colour slot), `scattering`,
  `absorption`, `film_ior`, `film_thickness`, phase asymmetry.  These
  are raw magnitudes: NEVER colour-converted, never spectrally
  uplifted, which is the whole point (`scattering 1000000` survives).

Binding a colour painter into a scalar slot is REFUSED, loudly, at
derive time -- it is not silently mangled any more:

```
ggx_material `mat_x`: parameter `alphax` is bound to `IPainter` chunk `pnt_wear`;
this slot now requires a `scalar_painter` (physical scalar, no JH spectral
uplift).  See docs/ISCALARPAINTER_REFACTOR.md.
```

**So how do you get spatially-varying ROUGHNESS?**  FOUR of
`scalar_painter`'s thirteen forms vary across a surface; the other nine
(`value`, `values`, `file`, `sellmeier`, `polynomial`, `function1d`,
`base`, `multiply`, `add`) are spatially constant:

1. `scalar_painter { expression <body> }` -- the texture-expression VM on
   the scalar pipe, over the full 3D context (`u v P Po N fw fwo`), with the
   noise builtins.  No colourspace, no uplift, by construction.  **This is
   the route to take**, and it is ONE chunk:

   ```
   scalar_painter
   {
       name        sp_wear
       param       cell_freq 3.5 min 0.5 max 12 step 0.25 label "Cell frequency"
       param       rough_lo 0.04 min 0 max 1 step 0.01 label "Polished"
       param       rough_hi 0.55 min 0 max 1 step 0.01 label "Weathered"
       def         f1 worley_f1(P*cell_freq, 1.0)
       expression  mix(rough_lo, rough_hi, clamp(f1, 0, 1))
   }
   ```
2. `scalar_painter { painter <name> channel <R|G|B|A> scale <s> bias <b> }`
   -- the any-painter bridge: drive the scalar from ANY colour painter you
   already declared (a worley field, a `domainwarp3d`, an
   `expression_painter`), as `out = bias + scale * channel(source)`.  It
   reads a POST-colourspace value, which is fine for a procedural mask and
   is not a spectral-fidelity path.  With an R/G/B/A channel it also takes
   `clamp_min <lo> clamp_max <hi>` (both, or neither), which clamp the RAW
   channel value BEFORE scale and bias (`out = bias + scale * clamp(raw)`),
   `nan_value <x>` (inside the clamp range; default `clamp_min`), the raw
   value used for a non-finite sample, and `square TRUE`, which squares `out`
   in the same evaluation (roughness -> GGX alpha:
   `scale 0.99 bias 0.01 clamp_min 0 clamp_max 1 square TRUE`).
3. `scalar_painter { function2d <name> scale <s> bias <b> }` -- wraps a
   named `IFunction2D` and evaluates it at the surface UV, as
   `out = bias + scale * f(u,v)`.  Author the field with
   `expression_function2d`, or use a `polynomial_function2d_painter` /
   `composite_function2d_painter`.  Right when the field genuinely belongs
   to the UV layout (brush grooves running along the tangent frame).
4. `scalar_painter { texture <image painter> channel <R|G|B> scale <s>
   bias <b> }` -- samples a declared `png_painter` / `jpg_painter` /
   `hdr_painter` / `exr_painter` / `tiff_painter` at the surface UV, with
   no colourspace conversion.  Use it when you actually have a
   roughness map on disk.

Once you have a varying field, `scalar_painter { add <field_a> <field_b>
weight_a <wa> weight_b <wb> }` layers a second field's detail ON TOP of
the first (`out = wa*a + wb*b`) without a zero in one operand zeroing
the whole result the way `multiply` would -- the idiom for "one field
drives the base value, a second small-amplitude field adds fine detail"
(e.g. a bridged roughness field plus a sub-pixel pore/kerf-mark field).

**If you would rather not hand-author it at all, call
`vary_material`** -- zero required arguments; it finds the material whose
microsurface is still a bare number, adds exactly the chunk above banded
around that number, and rebinds the slot, in one call and one undo step.
Its output is the idiom to copy.

**The trap inside the trap** (verified by render, not by reading): a 3D
SOLID painter is *accepted* as a `function2d` source -- every painter is
registered in the function-2D index -- but it collapses to a
**spatially CONSTANT** value.  The bridge calls `Evaluate(u,v)`, which
synthesises an intersection whose position is the origin, and a 3D
painter reads that position, not the UV.  So
`scalar_painter { function2d <a perlin3d/worley3d/domainwarp3d name> }`
derives clean, renders clean, and produces a flat number.  Feed the
`function2d` form a **UV-domain** source only.  (The same applies to
`function2d_painter`, the greyscale-colour wrapper.)

## Recipe 2 -- marble, with a polished/honed finish

`domainwarp3d_painter` on its own is the best marble in the set: the
warped coordinates give soft, wandering veins that no plain fBm
produces.  The same slab also carries a spatially-varying roughness
through the scalar pipe -- alternating polished and honed bands from an
`expression_function2d`, mapped into `[0.015, 0.515]` by the
`scale`/`bias` affine.  Look for the veins first (obvious) and the
banded sheen second (subtle -- specular width needs a directional key
to read at all).

```rise
RISE ASCII SCENE 7

uniformcolor_painter
{
	name	pnt_sky
	color	0.40 0.44 0.52
}

standard_shader
{
	name		global
	shaderop	DefaultPathTracing
}

pathtracing_pel_rasterizer
{
	samples					16
	pixel_filter			box
	oidn_denoise			FALSE
	radiance_map			pnt_sky
	radiance_background		TRUE
}

film
{
	width	128
	height	128
}

pinhole_camera
{
	location	0 1.9 2.3
	lookat		0 0.2 0
	up			0 1 0
	fov			48.0
}

uniformcolor_painter
{
	name	pnt_vein
	color	0.055 0.05 0.045
}

uniformcolor_painter
{
	name	pnt_stone
	color	0.60 0.58 0.53
}

# COLOUR pipe: warped noise -> wandering veins, in world space.
domainwarp3d_painter
{
	name			pnt_marble
	colora			pnt_stone
	colorb			pnt_vein
	octaves			4
	persistence		0.62
	warp_amplitude	3.0
	warp_levels		2
	scale			3.5 3.5 3.5
}

# SCALAR pipe, step 1: a UV field.  `u`, `v` are the surface UV;
# `param` declares a constant, `def` a let-binding, `expr` the value.
expression_function2d
{
	name	fn_polish
	param	bands 6.0
	def		s sin( u * bands * tau )
	expr	smoothstep( -0.35, 0.35, s )
}

# SCALAR pipe, step 2: wrap it as a PHYSICAL scalar.  out = bias + scale * f,
# so roughness sweeps 0.015 (polished) .. 0.515 (honed).  A colour painter
# would be REFUSED in the alphax/alphay slots below.
scalar_painter
{
	name		sp_polish
	function2d	fn_polish
	scale		0.5
	bias		0.015
}

uniformcolor_painter
{
	name	pnt_marble_spec
	color	0.5 0.5 0.5
}

ggx_material
{
	name		mat_marble
	rd			pnt_marble
	rs			pnt_marble_spec
	alphax		sp_polish
	alphay		sp_polish
	ior			1.55
	extinction	0.0
}

uniformcolor_painter
{
	name	pnt_floor
	color	0.28 0.28 0.3
}

lambertian_material
{
	name		mat_floor
	reflectance	pnt_floor
}

box_geometry
{
	name	slab
	width	2.4
	height	0.16
	depth	1.4
}

standard_object
{
	name		obj_slab
	geometry	slab
	material	mat_marble
	position	0 0.2 0
}

infiniteplane_geometry
{
	name	floor
	xtile	1.0
	ytile	1.0
}

standard_object
{
	name		obj_floor
	geometry	floor
	material	mat_floor
	position	0 -0.5 0
	orientation	-90 0 0
}

directional_light
{
	name		key
	power		2.9
	color		1.0 1.0 0.933
	direction	0.25 0.45 0.86
}
```

## Recipe 3 -- rusted iron: one expression field, two consumers

The composition-boundary idiom end to end.  ONE `expression_painter`
computes a scalar corrosion field (fbm, domain-warped by a second fbm, all
in world space).  Nothing about that chunk is a colour decision.  Then
`ramp_painter` turns the field into rust-through-to-metal colour with four
editable stops, and a `scalar_painter { painter ... }` bridge feeds the
SAME field into GGX roughness -- so the surface is rough exactly where it
is rusty, which is what makes it read as corrosion rather than as a
painted pattern.  Two consumers, one field, no second noise to keep in
sync.

```rise
RISE ASCII SCENE 7

uniformcolor_painter
{
	name	pnt_sky
	color	0.40 0.45 0.55
}

standard_shader
{
	name		global
	shaderop	DefaultPathTracing
}

pathtracing_pel_rasterizer
{
	samples					12
	pixel_filter			box
	oidn_denoise			FALSE
	radiance_map			pnt_sky
	radiance_background		TRUE
}

film
{
	width	112
	height	112
}

pinhole_camera
{
	location	0 1.5 3.4
	lookat		0 0.15 0
	up			0 1 0
	fov			42.0
}

# THE FIELD.  Scalar-typed (it broadcasts to grey on the colour pipe), and
# deliberately free of any colour decision.  Every knob is a `param` with a
# range, so the panel renders sliders and propose_patch retunes it by name.
expression_painter
{
	name		pnt_corrosion
	param		freq 2.6 min 0.5 max 12 step 0.1 label "Corrosion frequency"
	param		warp 0.55 min 0.0 max 2.0 step 0.05 label "Warp amount"
	param		contrast 1.9 min 0.5 max 4.0 step 0.05 label "Corrosion contrast"
	seed		13.0
	def			o vec3(seed, seed*1.7, seed*2.3)
	def			w vec3(fbm(P*freq+o, 3, 0.5, 2.0), fbm(P*freq-o, 3, 0.5, 2.0), fbm(P*freq+o*2.0, 3, 0.5, 2.0))
	def			n fbm(P*freq + w*warp, 5, 0.5, 2.0)
	expr		clamp(n*contrast + 0.5, 0, 1)
}

# CONSUMER 1 -- colour.  Four stops: sound metal, darkened metal, active
# rust, powdery bloom.  This is where a human edits the look.
ramp_painter
{
	name			pnt_rust
	input			pnt_corrosion
	channel			R
	interpolation	smooth
	stop			0.00  0.30 0.31 0.33
	stop			0.42  0.20 0.16 0.13
	stop			0.68  0.42 0.17 0.06
	stop			1.00  0.55 0.32 0.16
	color_space		Rec709RGB_Linear
}

# CONSUMER 2 -- the PHYSICAL SCALAR, off the SAME field, through the
# any-painter bridge: out = bias + scale * R, so roughness sweeps
# 0.08 (sound metal) .. 0.62 (powdery rust).
scalar_painter
{
	name		sp_rust_rough
	painter		pnt_corrosion
	channel		R
	scale		0.54
	bias		0.08
}

uniformcolor_painter
{
	name	pnt_iron_spec
	color	0.45 0.44 0.42
}

ggx_material
{
	name		mat_rusted_iron
	rd			pnt_rust
	rs			pnt_iron_spec
	alphax		sp_rust_rough
	alphay		sp_rust_rough
	ior			2.6
	extinction	3.0
}

uniformcolor_painter
{
	name	pnt_floor
	color	0.30 0.30 0.32
}

lambertian_material
{
	name		mat_floor
	reflectance	pnt_floor
}

box_geometry
{
	name	plate
	width	2.2
	height	0.22
	depth	1.3
}

standard_object
{
	name		obj_plate
	geometry	plate
	material	mat_rusted_iron
	position	0 0.2 0
	orientation	0 22 0
}

infiniteplane_geometry
{
	name	floor
	xtile	1.0
	ytile	1.0
}

standard_object
{
	name		obj_floor
	geometry	floor
	material	mat_floor
	position	0 -0.4 0
	orientation	-90 0 0
}

directional_light
{
	name		key
	power		3.0
	color		1.0 0.955 0.869
	direction	0.35 0.6 0.75
}
```

## Composition

- **Two colours plus a mask**: `blend_painter { colora colorb mask }`
  computes `colora * mask + colorb * (1 - mask)`, per channel.  So
  **mask 1 selects colora and mask 0 selects colorb** -- the opposite
  of the reading most people assume.  Any painter can be the mask; a
  coloured mask tints as well as blends.  That formula is `mode mix`,
  the default.  `mode multiply|screen|overlay|add` (P2.4, doc 88)
  combines colora and colorb with the named formula FIRST, and the
  mask then interpolates between that combination (mask 1) and colorb
  (mask 0) exactly as before -- e.g. `mode multiply` for a shadow-mask
  AO tint, `mode add` for an emissive glow layered on a base colour.
- **Nesting is usually simpler than blending.**  Every noise painter
  already interpolates `colora -> colorb`, and those two slots take
  PAINTERS, not just flat colours.  Putting one noise painter in
  another's `colora` (Recipe 1) gives multi-scale detail in two chunks,
  with no third mask painter to manage.
- **Wrap, do not replace**: `domainwarp3d_painter` is the standard
  "make this less regular" pass.  Reach for it before adding octaves.
- **One channel of something else**: `channel_painter { source channel }`
  pulls R/G/B/A out of any painter as greyscale -- how a packed
  metallic-roughness image is decomposed.

## What these painters cannot do

The 3D noise painters have **no contrast, gain, or remap control**, and
their output does not span `[0,1]`.  Measured on the wood/marble setups
above: `perlin3d` lands roughly in the middle half of the interval, and
`turbulence3d` clusters LOW (mostly `colora`).  Consequences:

- **Set `colora` and `colorb` further apart than the range you want.**
  A pair of similar browns yields a near-flat surface; near-black
  against a bright tan yields believable wood.
- If a texture renders "flat" or "washed out", that is almost always
  this, not a bug.  Do not chase it with more `octaves` -- separate the
  endpoints, or nest a second painter.
- When you need a genuine contrast curve (`smoothstep`, `pow`,
  thresholds) or a real remap, write the field as an `expression_painter`
  (3D, so it can sit in the same domain as the solid noises) and colourise
  it with `ramp_painter` -- that pair is the contrast and remap control
  the fixed noise painters lack.  `expression_function2d` does the same
  job in the UV domain only.

Also: `octaves` costs render time linearly, and
`reactiondiffusion3d_painter` pays a real simulation at scene-load
(`grid_size^3 * iterations`).  Keep both modest until the look is right.

## colorspace on painters

`uniformcolor_painter` reads `color` as ALREADY-LINEAR Rec.709.  Add
`colorspace sRGB` when the value came from a colour picker or a hex code,
or the material comes out too bright.  On the image painters,
`color_space Rec709RGB_Linear` is the verbatim-store idiom -- use it for
anything that is not colour (normal maps, masks, roughness maps), since
any other setting applies a real conversion and would warp the values.

## Adding relief -- `relief_modifier`

Every painter above can drive albedo (`IPainter`) or a physical scalar
(`IScalarPainter`).  None of them can tilt the SHADING NORMAL -- that is
what turns "a decal on plastic" into "a surface you could run a finger
over".  `relief_modifier` is one of three normal-perturbing modifiers (alongside
`normal_map_modifier` and `glint_modifier`) and the one that takes a
*painter field*, not an image, as its height:

```
scalar_painter
{
	name		wood_height
	expression	fbm(P*20.0, 4, 0.5, 2.0)   # any scalar_painter form -- expression, noise's
}                                             # channel, or a bridged colour painter (next line)

# ...or drive it straight off a colour painter you already have:
scalar_painter
{
	name		h2
	painter		some_colour_painter
	channel		R
}

relief_modifier
{
	name	wood_relief
	height	wood_height   # any scalar_painter -- ISCALARPAINTER TRAP applies (below)
	scale	0.004          # height amplitude, field units -> world units (domain surface)
	domain	surface        # surface (default, 3D, no texcoords needed) | uv
	step	0              # 0 = auto: half the pixel footprint on surface (falls back to 1e-3 only with no footprint), 0.01 on uv
	max_slope 0            # 0 = no clamp; set 0.5-1.0 whenever you raise `scale` (below)
}
```

- **`height` is ANY `IScalarPainter`** -- an `expression` scalar, a noise
  painter's channel, or an ordinary colour painter bridged with
  `scalar_painter { painter X channel R }` (the same bridge as every
  other physical-scalar slot; see the ISCALARPAINTER TRAP above).  It
  needs no texcoords: `domain surface` (the default) samples the field
  in world position via central difference in the tangent plane at the
  hit, so it works on UV-less geometry (`sdf_geometry`, heavily
  displaced meshes) exactly like the 3D noise painters do.  `domain uv`
  is the legacy-compatible mode (what the migrator emits, below).
- **Sign convention**: a POSITIVE height rises along +N (outward, toward
  the viewer for a convex surface) -- the opposite sign sinks the
  surface (carves cracks, creases, pores in). `scale` carries that
  sign; there is no separate "invert" flag.
- **`step` is auto by default** (`0`) -- it picks the finite-difference
  step from the pixel footprint on `domain surface` the same way the
  expression VM's noise builtins fade octaves, so relief fades toward
  flat at distance instead of aliasing. **Primary-hits-only, though**:
  every geometry populates that footprint (analytic primitives and SDFs
  included, since `docs/TEXTURE_FOOTPRINT_ANALYTIC_DESIGN.md`,
  2026-09-06 -- it was mesh-only before that), but no ray carries screen-
  space differentials after a scatter, so on a surface reached through a
  bounce the footprint is unknown, there is no distance fade, and the
  step used is just the `1e-3` floor or your explicit `step`
  (`docs/RELIEF_MODIFIER_DESIGN.md` §3.3). Set it explicitly when you
  need a specific frequency floor, or when you want a floor other than
  `1e-3` -- remembering it is a FLOOR: where a footprint exists and HALF
  of it is larger, half the footprint wins.  (Half, because `step` is the
  HALF-step and the difference spans twice it, so `step = fw/2` makes the
  stencil span exactly one pixel.  A `step` smaller than that is silently
  raised on a primary hit -- there is deliberately no way to ask for a
  sub-footprint stencil there.)
- **`max_slope` is what makes a FINE field legible.** Set it around
  **0.5-1.0 whenever you raise `scale`.** The default `0` is no clamp, and
  an unclamped fine field has no usable amplitude: too small and the
  detail sits below the pixel footprint (invisible), large enough to read
  and the shading normal leans so far that it passes the geometric
  horizon as seen from the ray or the light, the materials'
  geometric-horizon gate rejects nearly every sampled direction, and the
  surface goes **BLACK** in bands and speckle. `max_slope` bounds the
  tilt (it is a SLOPE: `1.0` = 45 degrees, `0.577` = 30) by rescaling the
  gradient with its **direction preserved**, so raising `scale` deepens
  the shallow parts of the field while the clamp holds the peaks --
  which is the opposite of what dialling `scale` down does. **Go lower
  than 0.5 on a surface seen at a grazing angle** -- a table top, a
  floor, a wall seen edge-on -- because a grazing view puts the horizon
  much closer, so a smaller tilt reaches it; the shipped
  `weathered_workbench` bench top measured its knee at `0.30`. Also
  expect `scale` to **approach a ceiling** once the clamp binds -- full
  saturation needs EVERY gradient in the field past the bound, so a fine
  field with a spread of slopes (an fbm) still moves a little as `scale`
  rises (measured -- `scale` 0.15/0.25/0.40 are within ~3% of each other
  at `max_slope 0.30`, not identical). Details and the full sweep in
  `docs/RELIEF_MODIFIER_DESIGN.md` 3.2 and 12 (Phase 5 addendum).
- **Composing more than one modifier on an object** uses `modifier_stack`,
  applied in the order the members are listed:

  ```
  modifier_stack
  {
  	name		hull_finish
  	modifier	hull_normalmap    # normal_map_modifier -- coarse panel detail
  	modifier	hull_relief       # relief_modifier -- fine rivets/scratches
  	modifier	hull_glint        # glint_modifier -- LAST, so its facet search
  }                                  # sees the already-perturbed normal
  ```

  Put `glint_modifier` **last** in any stack that includes it -- it
  searches for a reflective facet against whatever normal field it is
  handed, so it should see the final, fully-perturbed surface, not an
  intermediate one.

`bumpmap_modifier` (UV-only, sampled an `IFunction2D` at `ptCoord`) was
**REMOVED on 2026-09-06**.  A scene that still carries one no longer
parses: it is refused with a diagnostic naming the replacement and the
migrator.  `relief_modifier` is that replacement for every material --
it takes any scalar field instead of only an `IFunction2D`, and it can
run in the `surface` domain on geometry that has no UVs at all.  An
older scene migrates losslessly with `tools/migrate_scenes_relief.py`
(dry-run first: `--dry-run -v`); see `docs/RELIEF_MODIFIER_DESIGN.md` §7
for the exact scale-sign algebra it applies.  Do not author a
`bumpmap_modifier` chunk.

`validate`/render results carry a `DESIGN_FLAT_RELIEF` advisory (a
"decal on plastic" detector) when an object's material paints a
spatially-varying colour onto a surface whose shading normal never
changes. Binding ANY modifier silences it (a `relief_modifier` is the
fix this note is teaching, but a `normal_map_modifier`/`glint_modifier`,
or a `modifier_stack` naming either, silences it
too, since the claim is only "the shading normal is inert here"). It asks
what the RENDERED surface carries, not what the chunk literally spells, so
it is also silent when the modifier is **inherited** through `source`
instancing, when **every operand** of a `csg_object` binds one, or when an
**enclosing** `csg_object` binds one over an operand. (`modifier none` on
an instancing copy clears the inherited one, so such a copy does fire.)

It will not fire on a colour that only looks varying: an all-uniform
`blend_painter`/`ramp_painter`/`mapping_painter`/`channel_painter`/`uv_transform_painter` chain
is a flat colour, a slot `add_wetness` rewrote is a wet film (a film
conforms to relief rather than adding it), and a varying `emissive` is a
painted glow — none of them is a relief cue. It DOES look through a
`coated_material`/`fabric_material`/`composite_material` at the base it
wraps, because that is the surface the relief would go on.

## Organic, not generated: authoring surfaces that read as real

A surface reads as generated when it has everything a real one lacks:
ISOTROPIC noise (no grain, no direction), UNIFORM density across the
whole surface instead of a few spots where something actually happened,
no link between the pattern and the object's own geometry (an edge that
never wears, a crevice that never collects dirt), CONTRAST past what the
material really has, and every feature at the same scale.  That is not a
shortage of noise types -- it is a shortage of AUTHORING ORDER: structure
first, tied to the object, sized to what the camera resolves, noise
added last and anisotropically.  The rules below are that order.

- **Camera-first feature sizes.**  Author the camera first, then size
  features from its PIXEL FOOTPRINT -- paint `fw` onto the surface and
  read percentiles back, since on-screen spacing can run several times
  the world-unit number typed.  Anything near one pixel carries no
  shape; send it to roughness only, never colour or relief.
- **Structure before noise.**  Build the real form first (rings around a
  pith, an ASYMMETRIC sawtooth for banding -- flat plateau, narrow dark
  band, an abrupt snap back -- `cellhash` giving each ring/cell its own
  character instead of a carbon copy).  Noise WARPS that structure; it
  never generates it.
- **Anisotropy.**  Every noise term gets a direction and an along/across
  ratio; isotropic noise is the most reliable "generated" tell.  Keep a
  fine warp under roughly a quarter of the smallest structural spacing so
  it raggeds edges without dissolving them; reserve coarser, larger warps
  for wavelengths coarser than that spacing, where they move neighbouring
  features together instead of scrambling them.
- **Geometry signals.**  Drive variation from the object's own shape --
  `occlusion()` for dirt in a crevice, `convexity()` for hand-worn polish
  on an edge, `curv`/`curvR` for local differential curvature, or a
  component of `N` for a gravity- or sun-driven effect.  `curv` and
  `curvR` are populated via `ri.derivatives` on analytic curved primitives
  (spheres, tori, cylinders, ellipsoids, patches) as well as
  indexed/displaced meshes and SDFs (0 on flat planes/boxes).  By
  contrast, `occlusion()`, `convexity()`, and `thickness()` require
  `ISurfaceSignalProvider` on SDFs and indexed/displaced meshes; on
  analytic primitives `occlusion()` returns its neutral 1 and
  `convexity()` its neutral 0, so each mask lights nothing rather than
  everything.
- **Rare events, hand-placed, not uniform texture.**  One knot, one
  check, a few resin lines -- thresholded off a low-frequency field or
  placed directly, quiet everywhere else.  Uniform busy-ness is the
  other half of "obviously generated".
- **One field drives colour, roughness, and relief.**  Author a single
  scalar field and bridge it three ways: `ramp_painter` for colour, a
  `scalar_painter` bridge into roughness, the same field raw into
  `relief_modifier`.  Ridge, dark band and dull sheen become one feature
  seen three ways -- what independent per-channel noises can't fake.
  Refinement (`weathered_workbench`, 2026-09-10): a term about the
  surface's HISTORY (dirt, wear, stains) is not a term about its SHAPE.
  Feed relief the shape channel only; a raw-bound history term carves the
  dirt (591 near-black pixels per 10 000 on the bench top until the field
  was split).
- **Lighting that reveals relief.**  A small, low key light raking
  ACROSS the grain (not along it), plus a soft fill so the shadow side
  doesn't go dead.  Panel SIZE matters as much as angle: a broad source
  washes out fine shading; shrinking it (raising exitance to compensate)
  can buy as much detail as an entire relief-amplitude sweep.
- **The iron rule.**  Silhouette says what the object is; a noise cloud
  on the wrong shape says nothing.  Two boxes under an isotropic Worley
  field is not a vise (that is what `weathered_workbench`'s vise was
  before it became a fifteen-part `sdf_geometry` bench vise) -- cut the
  silhouette to match first, then apply the rest of this doctrine to its
  surface.

Traps the toolbox itself sets:

- **The clamp eats the detail.**  `clamp(expr, 0, 1)` on a field summing
  near zero pins a region at exactly 0, and every finer term added there
  is INVISIBLE, not attenuated.  Use `floor` instead; probe the field
  (paint it on a lambertian under a flat white environment, read
  percentiles) and set ramp stops against those measured values, not the
  nominal `[0,1]`.
- **`step 0` in `relief_modifier` only floors at 1 mm when the hit has NO
  pixel footprint** (`## Adding relief -- relief_modifier` above,
  2026-09-06 footprint-deferral fix) -- on a primary hit with a footprint,
  `step 0` now resolves to half that footprint instead, however small it
  is, so a close-up shot with millimetre-scale relief no longer needs a
  hand-picked `step` just to beat the floor.  The 1 mm floor still applies
  verbatim on hits with no footprint (secondary/bounce hits, or any camera
  that doesn't set ray differentials).  Set `step` explicitly when you want
  a floor other than 1 mm in THAT case, or to raise the effective step
  above what the footprint alone would give.
- **A smooth colour gradient across a ring reads as a row of rods.**
  Hold one flat plateau across the field range a plateau occupies; check
  by rendering the relief-OFF control -- if it still looks fluted, the
  fluting is colour, not shape.
- **Over-contrast is itself a generated tell.**  Real pine is nearer
  2.5-3:1 early:late; 15-20:1 both announces the render and drowns the
  relief that would read as carved.  Reserve the darkest stops for rare
  events, not the bulk material.
- **A structural axis parallel to the surface gives stripes, not
  arches** -- tilt it.  A symmetric profile at a boundary (a sine) reads
  as corduroy; use an asymmetric one.
- **`curv` thresholds are per-object** (normalised by bbox diagonal): a
  threshold near 1 on one object can want to be near 25 on another --
  probe the field's range before thresholding.  **`convexity(r)` exists
  precisely so you do not have to**: it is a radius-sampled [0,1] whose
  values have fixed geometric meanings (0.5 = a 90-degree arris, 0.75 =
  a three-face corner) on every object at every scale, so a threshold
  written once ports.  Reach for `curv` only when you actually want the
  signed differential bending -- concave vs convex, at no particular
  scale -- and for `convexity(r)` whenever you mean "wear the edges about
  `r` across".
- **`1 - occlusion(r)` no longer needs a threshold to stay off convex
  edges.**  Older scenes wrap it in something like
  `smoothstep(0.62, 0.18, occ)`; that was a workaround for an estimator
  that reported a residual on merely convex CSG edges (and could not tell
  a convex arris from a concave valley at all).  Since 2026-09-06
  occlusion is defined against the planar reference and reads exactly 1
  on flat surfaces AND on convex edges, so the raw complement is the
  right thing to write.  Copying the old threshold forward only throws
  away shallow cavities.

Worked example: the header comment of
`scenes/FeatureBased/Textures/plank_closeup.RISEscene` carries the full
doctrine and a "what was tried and was wrong" log this section distils;
its specific numbers (ramp stops, ring spacing, contrast ratio) are
scene tuning, not transferable constants.  For `step`/`max_slope`
mechanics see `## Adding relief -- relief_modifier` above.

## Discovery

- `read_schema {category:"painter"}` -- every kind, one line each.
  Cheap; do this before guessing a name.
- `read_schema {keywords:["expression_painter","ramp_painter",
  "scalar_painter","perlin3d_painter","worley3d_painter",
  "blend_painter"]}` -- batch the ones you picked.
  Each parameter carries its meaning and its real parser default.
- `vary_material` -- zero required arguments; makes the most prominent
  bare-number microsurface in the scene vary, in one call.  Its output is
  a worked example of the `param`-with-a-range contract above.
- `add_wear` -- zero required arguments; rewrites the most prominent flat
  colour into the curvature wear composition (edge mask `clamp(curv*k +
  noise, 0, 1)`, crevice mask `clamp(-curv*k + noise, 0, 1)` deepened by
  `occlusion()`), banded around the values already there, and adds the
  matching roughness field -- one call, one undo step.  Hand-authoring
  the same idea, prefer `convexity(r)` over `clamp(curv*k, 0, 1)` for the
  edge mask: it needs no per-object `k`.
- Colour-slot vs scalar-slot wiring, material starters, and the glass /
  metal "needs something to reflect" rule live in
  `read_skill {name:"materials-and-media-basics"}` -- read that one for
  the material, this one for what fills its colour slot.
