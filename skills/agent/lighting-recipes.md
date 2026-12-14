# Lighting Recipes
> hook: Read when adding or tuning lights — three-point setups, environment/IBL, emissive geometry, or when brightness/units look wrong.

## Which light kind to use (read this first)

**Most scenes should be lit by AREA LIGHTS** — a real emitting surface
in the scene.  That is the only kind with real area, so it is the only
one that gives soft shadows and physical falloff.  Reach for it first.

**A rectangular panel is ONE chunk, `rect_light`:**

```
rect_light
{
	name		window_light
	center		0 4 0
	size		2 1
	facing		0 -1 0
	color		1.0 0.95 0.85
	exitance	6000
}
```

`center` is the panel's centre, `size` is `width height`, and `facing`
is the direction it emits toward — a ceiling panel lighting the floor is
`0 -1 0`, and the back face does not emit at all.  `exitance` is
brightness **per unit area**, so the same number on a panel twice the
size delivers twice the light; it must be > 0, and there is **no
`power`** on this chunk (a `power` line fails the load).  Because it is
an ordinary object, the camera sees its surface wherever it is: point it
away from the camera, or put it outside the frame, unless a visible
glowing panel is what the shot wants.

**A glowing solid — a bulb, an orb, a lamp body — is ONE chunk,
`shape_light`:**

```
shape_light
{
	name		bulb_light
	shape		sphere
	center		0 3 0
	size		0.15
	color		1.0 0.92 0.8
	exitance	400
}
```

`shape` is `sphere` (one `size` number, the radius), `ellipsoid` (three,
the semi-axis radii), `box` (three, width height depth) or `cylinder`
(two, radius height — stands on +Y until `orientation` turns it).
`center` is world-space; `orientation` is an optional Euler rotation in
degrees, default `0 0 0`.  **There is no `facing` on this chunk and none
is needed**: every one of these shapes is a closed solid whose surface
normal points outward everywhere, so it emits outward over its whole
surface and nowhere inward.  `exitance` is the same per-unit-area
quantity `rect_light` takes, must be > 0, and there is **no `power`**
here either.

For an emitter of any **other** shape — a mesh fixture, a torus, a
curved patch — write the four chunks `rect_light` and `shape_light` both
expand into: painter → `lambertian_luminaire_material` → geometry →
`standard_object`.  That is what "Emissive geometry (area light)" below
builds.

`hosek_wilkie_skylight` is fine — a physically based analytic sun-and-sky
(see "Environment / IBL").

`omni_light`, `spot_light` and `directional_light` are **zero-area
idealizations**: the light arrives from a single point or from infinity,
their shadows have hard edges with no penumbra at any distance, and
nothing about them appears in the frame.  Use them for the special cases
that want exactly that — a stand-in sun with no sky, a hard key, a cheap
probe while iterating — not as the default way to light a scene.  The
three-point recipe immediately below is written with them because it is
the cheap, fast setup; swapping its key for an emissive quad is a
one-for-one substitution and gives softer, more physical shadows.

**Every insert of one of these three kinds needs confirmation** on this
agent surface — unconditional, from the first request, not past a free
allowance (the free budget of 2 this shipped with on 2026-08-12 was
removed 2026-08-13: it exempted exactly the uses this confirmation
exists to make deliberate).  The insert is refused once — stating the
physics and the alternatives — and lands when the identical request is
re-issued unchanged.  `shape_light`, `rect_light`, an emissive object
and `hosek_wilkie_skylight` carry no confirmation requirement at all.

**`ambient_light` is refused.**  `insert_chunk`, `insert_chunks`,
`light_scene` and the value-splice path all reject it, in every phase and
with the build protocol off.  It contributes the same `color * power` at
every shading point, has no position and no direction, and casts no
shadow ray — so it produces neither a shadow nor any falloff.  A
path-traced scene that reads too dark wants a bigger or brighter emitting
surface (a `rect_light`, or a bigger `exitance` on the one it has), or a
sky, not a constant term.

## Three-point lighting

> A light's `color` (on `omni_light`, `spot_light`, `directional_light`,
> `ambient_light`) is **linear Rec.709** by default — a numerical weight,
> the same convention `uniformcolor_painter`'s `color` uses, not a
> perceptual value.  Add `colorspace sRGB` on the light chunk only when
> pasting a colour-picker swatch or a hex code.  This has been the
> convention since 2026-09-02; before that, lights silently gamma-decoded
> `color` as sRGB.  See docs/SCENE_CONVENTIONS.md §4 ("Lights").

Key = a spot aimed at the subject; fill = a dim omni opposite the key;
rim = a directional from behind-above to separate subject from
background.

**A warm key light ALONE crushes the scene to orange -- always pair it
with a fill.** This is the single most common lighting failure on a
"warm"/"cozy"/"pastel" brief: authors give the room one warm light
(exitance like `1.0 0.6 0.3`) and nothing else, so every shadow falls to
near-black with no blue in it at all, and the whole frame reads as a
muddy amber blob -- not the warm-but-readable room the brief wanted.
Measured: a warm key over grey walls with NO fill renders at a
red-to-blue channel ratio of ~3-40 (the higher the more crushed);
adding even a dim fill pulls it back to ~1.4-2.2 and the form becomes
legible. So on any warm brief: place the warm key, then add a SECOND,
dimmer light -- a cool-ish fill (`0.4 0.55 0.8`, ~half the key's scale)
is best because it puts blue back into the shadows, but even a neutral
or gently-warm fill rescues it. "Warm" means warm KEY, not warm-only;
the shadows still need light in them. If a render comes back visibly
orange or you cannot make out the subject's shading, you are missing
the fill.  Remember: `direction` on a directional light points
FROM-surface-TO-light; spots aim with `position` + `target` instead.
The floor is deliberate: without a backdrop there is nothing for the
fill to lift or the rim to separate the subject FROM.  Samples 64
renders reasonably clean at this size; production quality wants
several hundred.

```rise
RISE ASCII SCENE 7

standard_shader
{
	name		global
	shaderop	DefaultPathTracing
}

pathtracing_pel_rasterizer
{
	samples			64
	pixel_filter	box
	oidn_denoise	FALSE
}

film
{
	width	128
	height	128
}

pinhole_camera
{
	location	0 1 6
	lookat		0 0.5 0
	up			0 1 0
	fov			40.0
}

uniformcolor_painter
{
	name	pnt_subject
	color	0.72 0.58 0.42
}

uniformcolor_painter
{
	name	pnt_floor
	color	0.4 0.4 0.4
}

lambertian_material
{
	name		mat_subject
	reflectance	pnt_subject
}

lambertian_material
{
	name		mat_floor
	reflectance	pnt_floor
}

sphere_geometry
{
	name	sph
	radius	1.0
}

standard_object
{
	name		subject
	geometry	sph
	material	mat_subject
	position	0 0.5 0
}

# The floor the shadows fall on (an infinite plane defaults to the XY
# plane; rotate -90 about X to lay it flat).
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

# KEY: bright, warm, above-front-right.  inner/outer are cone
# half-angles in degrees; power falls off as 1/r^2.
spot_light
{
	name		key
	power		60
	color		1.0 0.89 0.692
	position	3 4 4
	target		0 0.5 0
	inner		20
	outer		45
}

# FILL: dim, cool, front-left -- lifts the key's shadows.
omni_light
{
	name		fill
	power		12
	color		0.448 0.604 1.0
	position	-4 1 4
}

# RIM: from behind-above (negative Z = behind the subject, since the
# camera is at +Z).  direction is FROM-surface-TO-light.
directional_light
{
	name		rim
	power		2.0
	color		1 1 1
	direction	-0.2 0.6 -0.77
}
```

**A quick varied subject material.** The demo above gives the subject a
warm clay `uniformcolor_painter` so the three lights' colour separation
reads cleanly (note: the old view-angle `iridescent_painter` look-alike
is deprecated — use `ggx_material` with `fresnel_mode thinfilm` for
physical thin-film interference); for a subject with real surface
texture instead, `insert_material_scaffold {family:"brushed_metal",
name:"fixture1", tone:"0.55 0.56 0.6", wear:0.5, scale:4.0}` expands
into a wired `ggx_material` (`tmpl_fixture1_mat`, `fresnel_mode
schlick_f0`) with
both `alphax`/`alphay` bound to a spatially-varying scalar field, in
one call -- point `mat_subject`'s slot at it, or reference it from a
fresh `standard_object.material`.

## Environment / IBL

`radiance_map` on the rasterizer names a painter used as the
environment; `radiance_background TRUE` also shows it behind the
scene.  Any painter works — a `uniformcolor_painter` gives a constant
dome (below); for a real light probe use an `hdr_painter` with
`file lightprobes/<name>.hdr` and scale with `radiance_scale`.  Pick
a subject color/albedo with CONTRAST against the dome — a white
sphere inside a bright uniform dome converges to the dome color and
disappears into the background.  A uniform dome also gives flat,
shadowless shading — physically correct, since the incident light is
identical from every direction; use an `hdr_painter` probe when you
want directional modelling and soft shadows.

```rise
RISE ASCII SCENE 7

uniformcolor_painter
{
	name	pnt_sky
	color	0.5 0.65 0.9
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
	radiance_scale			1.0
	radiance_background		TRUE
}

film
{
	width	128
	height	128
}

pinhole_camera
{
	location	0 0 5
	lookat		0 0 0
	up			0 1 0
	fov			40.0
}

uniformcolor_painter
{
	name	pnt_rust_dark
	color	0.25 0.08 0.04
}

uniformcolor_painter
{
	name	pnt_rust_bright
	color	0.6 0.15 0.1
}

# Ridged/veiny turbulence reads as oxidation mottle -- a flat rust
# colour is exactly the amateur-render tell procedural-textures warns
# about.
turbulence3d_painter
{
	name		pnt_rust
	colora		pnt_rust_dark
	colorb		pnt_rust_bright
	octaves		4
	persistence	0.6
	scale		4.0 4.0 4.0
}

lambertian_material
{
	name		mat_rust
	reflectance	pnt_rust
}

sphere_geometry
{
	name	sph
	radius	1.0
}

standard_object
{
	name		obj_sphere
	geometry	sph
	material	mat_rust
}
```

## Emissive geometry (area light)

This is the GENERAL form, for an emitter that is neither a rectangle
nor one of `shape_light`'s four solids (sphere, ellipsoid, box,
cylinder) — see "Which light kind to use" at the top.  A rectangular
panel is one `rect_light` chunk; a glowing solid is one `shape_light`
chunk; both expand into exactly this.

A `lambertian_luminaire_material` turns any object into an area
emitter: `exitance` is the emission color painter, `scale` the
brightness, `material` the underlying surface (`none` = pure emitter).
Prefer area emitters over point lights for soft shadows and for BDPT /
VCM scenes; prefer point/omni lights for cheap hard-shadow setups.
**Winding rule**: the quad's vertex ORDER picks the emitting side — the
normal is `Cross(ptb - pta, ptd - pta)` and emission only leaves that
face, so if an emissive quad gives a black render, flip the point order.
With `doublesided TRUE` (the default) the quad emits from BOTH faces;
set it `FALSE` for a one-way panel.

```rise
RISE ASCII SCENE 7

standard_shader
{
	name		global
	shaderop	DefaultPathTracing
}

pathtracing_pel_rasterizer
{
	samples			16
	pixel_filter	box
	oidn_denoise	FALSE
}

film
{
	width	128
	height	128
}

pinhole_camera
{
	location	0 0 3.5
	lookat		0 0 0
	up			0 1 0
	fov			40.0
}

uniformcolor_painter
{
	name	pnt_albedo
	color	0.5 0.5 0.5
}

lambertian_material
{
	name		mat_diffuse
	reflectance	pnt_albedo
}

sphere_geometry
{
	name	sph
	radius	0.8
}

standard_object
{
	name		obj_sph
	geometry	sph
	material	mat_diffuse
}

# The floor that shows the area light's soft falloff gradient.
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
	material	mat_diffuse
	position	0 -0.8 0
	orientation	-90 0 0
}

uniformcolor_painter
{
	name	pnt_emit
	color	1.0 1.0 1.0
}

lambertian_luminaire_material
{
	name		mat_emit
	exitance	pnt_emit
	scale		30.0
	material	none
}

# The emitter: a horizontal quad ABOVE-RIGHT of the sphere (off the
# camera axis, so the gradient it casts is actually visible).  This
# point order makes the quad emit DOWNWARD, toward the scene.
clippedplane_geometry
{
	name	quad_emit
	pta		0.9 1.8 0.2
	ptb		2.1 1.8 0.2
	ptc		2.1 1.8 1.4
	ptd		0.9 1.8 1.4
}

standard_object
{
	name		obj_emit
	geometry	quad_emit
	material	mat_emit
}
```

## Atmospheric volumes

A hand-built "atmosphere" is easy to get wrong two ways: a uniform-
density sphere/box filled with a plain `homogeneous_medium` never
swirls (it looks like a flat grey haze, not drifting mist or smoke),
and the medium is USELESS unless an object's `interior_medium` binds
it -- a medium chunk sitting unreferenced in the document does nothing.

**A one-call elongated, swirling volume: `volume_bank`.**
`insert_geometry_scaffold {family:"volume_bank", name:"mist1",
size:1.4, aspect:2.2, detail:0.6, tone:"0.75 0.8 0.85"}` expands a
fully-wired atmospheric bank in one call: an elongated ellipsoid
container, a `null_boundary_material` boundary (unit transmission, so
the container's own surface is invisible -- no glass-bubble glint
under bright lights), and a `painter_heterogeneous_medium` whose
density is a domain-warped fbm `expression_painter` multiplied by a
radial falloff that reaches ZERO at the container's edge -- so the
volume genuinely drifts and swirls, and fades out like mist rather
than ending in a hard rim.  `aspect` elongates the bank
along its local X axis (a horizontal drift, not a ball of fog);
`detail` raises the noise field's warp amplitude and frequency
together for a wispier, more turbulent result; `tone` tints what the
medium scatters (and, inversely, what it absorbs) -- a cool pale blue
like the example above reads as mist, a warm dim orange as smoke or
haze.  Unlike every other `insert_geometry_scaffold` family, this ONE
family also emits the null-boundary material AND a `standard_object`
binding geometry + material + `interior_medium` together (returned as
`material`/`medium`/`object`, each `{name,kind}`) -- a bare volume
graph would otherwise do nothing, and the medium's density field is
anchored in WORLD SPACE at creation time, so the scaffold has to place
the object itself to keep the density aligned with the container.  The
call's result carries a factual `message`.  The density fades to
zero at the container surface around its `center` def (the origin as
emitted), in WORLD space: if you MOVE the object, shift the medium's
`bbox_min`/`bbox_max` and the density's `center` by the same offset;
if you RESCALE it, scale the bbox and the radii in the `rel` def.
Skip that and the volume renders empty or cut off.

## Power / units guidance

- Directional: radiance = `color * power`, no distance falloff.
  `power 3.14` is a good starting key.  (`ambient_light` is refused —
  see "Which light kind to use" at the top.)
- Omni & spot: `color * power / r^2` — scale power with the SQUARE of
  the distance (a light 10 units away needs ~100x the power of one at
  1 unit).
- Luminaire `scale` multiplies exitance directly; 10-150 is a typical
  range for a small quad lighting a room-sized scene.  `exitance` on a
  `rect_light` or a `shape_light` is that same number: brightness per
  unit area, so the light delivered scales with the emitter's AREA --
  doubling a panel's width doubles it, and doubling a sphere
  `shape_light`'s radius quadruples it.
- If everything is black: check the directional `direction` sign first
  (FROM-surface-TO-light), then power magnitudes; for an emissive
  quad, check the vertex winding (it picks the emitting side).
