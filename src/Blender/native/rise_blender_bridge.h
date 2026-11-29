#ifndef RISE_BLENDER_BRIDGE_H
#define RISE_BLENDER_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define RISE_BLENDER_EXPORT __declspec(dllexport)
#else
#define RISE_BLENDER_EXPORT
#endif

#define RISE_BLENDER_API_VERSION 28

#ifdef __cplusplus
extern "C" {
#endif

enum rise_blender_projection_type {
	RISE_BLENDER_CAMERA_PERSPECTIVE = 0,
	RISE_BLENDER_CAMERA_ORTHOGRAPHIC = 1,
	// ABI v25 — RISE `fisheye_camera` (sine-projection hemisphere up to 180 deg).
	// `fov_y_radians` carries the fisheye angular FOV in (0, pi]; the bridge
	// converts it to `scale = 2 * sin(fov / 2)`.
	RISE_BLENDER_CAMERA_FISHEYE = 2
};

enum rise_blender_light_type {
	RISE_BLENDER_LIGHT_POINT = 0,
	RISE_BLENDER_LIGHT_SPOT = 1,
	RISE_BLENDER_LIGHT_SUN = 2,
	RISE_BLENDER_LIGHT_AREA = 3,
	RISE_BLENDER_LIGHT_AMBIENT = 4
};

enum rise_blender_painter_kind {
	RISE_BLENDER_PAINTER_UNIFORM = 0,
	RISE_BLENDER_PAINTER_TEXTURE_PNG = 1,
	RISE_BLENDER_PAINTER_TEXTURE_EXR = 2,
	RISE_BLENDER_PAINTER_TEXTURE_HDR = 3,
	RISE_BLENDER_PAINTER_TEXTURE_TIFF = 4,
	RISE_BLENDER_PAINTER_BLEND = 5,
	RISE_BLENDER_PAINTER_TEXTURE_JPEG = 6,
	// UV-transform wrapper.  `painter_a_name` is the source painter
	// (typically a texture painter); `uv_offset_*`, `uv_rotation`,
	// `uv_scale_*` are the affine transform applied to (u, v) before
	// the source is sampled.  Matches the KHR_texture_transform
	// convention RISE's UVTransformPainter implements.  Used by the
	// exporter to honour Blender's Mapping node (vector_type=POINT)
	// between a Texture Coordinate and an Image Texture node.
	RISE_BLENDER_PAINTER_UV_TRANSFORM = 7,
	// ABI v19 — Expression painter (`IJob::AddExpressionPainter`).
	// `expression` holds the compiled RISE expression string (e.g.
	// procedural Voronoi / Noise / White Noise / Mix / Hue-Sat subgraphs).
	RISE_BLENDER_PAINTER_EXPRESSION = 8
};

enum rise_blender_color_space {
	// Native working-space linear (`Rec709RGB_Linear`) — bypasses both
	// gamma decoding and colour-space matrix conversion.  Required for
	// non-colour scalar data and normal-map painters so RGB-encoded
	// surface tangents stay bit-exact.
	RISE_BLENDER_COLOR_LINEAR = 0,
	RISE_BLENDER_COLOR_SRGB = 1,
	// Deprecated Stage-A alias for `RISE_BLENDER_COLOR_LINEAR`, retained
	// for ABI v4+ binary compatibility with older add-on callers that
	// passed `2` under its documented bit-exact normal-map passthrough
	// contract (when RISE's internal working space was ROMM RGB).
	RISE_BLENDER_COLOR_ROMM_LINEAR = 2
};

// ABI v14 Alpha socket modes bind scalar material coverage (DL-214).
// OPAQUE ignores alpha, CLIP deterministically applies alpha_threshold,
// and BLEND (including Blender HASHED) stochastically accepts coverage.
enum rise_blender_alpha_mode {
	RISE_BLENDER_ALPHA_OPAQUE = 0,
	RISE_BLENDER_ALPHA_CLIP = 1,
	RISE_BLENDER_ALPHA_BLEND = 2
};

enum rise_blender_modifier_kind {
	RISE_BLENDER_MODIFIER_BUMP = 0,
	RISE_BLENDER_MODIFIER_NORMAL_MAP = 1,
	// ABI v20 — 3D surface-domain ReliefModifier (`IJob::AddReliefModifier`
	// with domain="surface").  Used for procedural ShaderNodeBump height
	// graphs (expression_painter) that depend on 3D object/world/generated
	// coordinates rather than UV image texels.  `source_painter_name` names
	// an already-registered colour painter (typically PAINTER_EXPRESSION);
	// the bridge wraps channel R via PainterChannelScalarPainter.  `scale`
	// uses Blinn's elevation sign convention directly (+strength*distance
	// for Invert OFF, -strength*distance for Invert ON); `window` is the
	// surface-domain central-difference half-step (<= 0 = auto footprint).
	RISE_BLENDER_MODIFIER_RELIEF = 2,
	// ABI v23 — Ordered composition of previously-registered modifiers
	// (`IJob::AddModifierStack`).  Uses `stack_member_names[0..num_stack_members-1]`.
	RISE_BLENDER_MODIFIER_STACK = 3,
	// ABI v23 — Weighted normal blend of two modifiers (`IJob::AddBlendedModifier`).
	// Uses `blend_a_name` (nullable = unperturbed normal), `blend_b_name`
	// (nullable = unperturbed normal), and `blend_weight_painter_name` (scalar
	// literal, IScalarPainter, or scalar IPainter name).
	RISE_BLENDER_MODIFIER_BLEND = 4
};

enum rise_blender_material_model {
	RISE_BLENDER_MATERIAL_LAMBERT = 0,
	RISE_BLENDER_MATERIAL_GGX = 1,
	RISE_BLENDER_MATERIAL_DIELECTRIC = 2,
	RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS = 3,
	// ABI v13 (DL-186, docs/DEBT_LEDGER.md).  Principled BSDF Subsurface
	// -> `randomwalk_sss_material`.  A SEPARATE model, not a PBR wrap
	// (mirrors the pre-existing PBR-vs-DIELECTRIC mutual exclusivity a
	// few lines below `add_pbr_metallic_roughness_material` in
	// rise_blender_bridge.cpp: Blender's own Principled BLENDS
	// diffuse/SSS by weight rather than layering SSS under a separate
	// specular stack, so RISE models it the same way, one surface
	// material).  Reads only the `subsurface_*` fields on
	// `rise_blender_material` below; `sheen_*`/`coat_*` do not apply --
	// neither has a PBR base to wrap when this model is selected.
	RISE_BLENDER_MATERIAL_RANDOMWALK_SSS = 4,
	// ABI v21 — RISE `mix_material`: bounded convex response-coefficient
	// blend of leaf materials with optional per-leaf modifiers and
	// optional pass-through weight.  Reads `mix_children`,
	// `num_mix_children`, and `mix_passthrough_painter_name` below.
	// Child materials and modifiers must appear earlier in the scene
	// arrays than the mix material that references them.
	RISE_BLENDER_MATERIAL_MIX = 5,
	// ABI v24 — RISE `rough_dielectric_material`: non-absorbing GGX
	// dielectric with reciprocal multiscatter energy compensation.
	// Reads `ior_painter_name` (supports `dispersion_abbe` Cauchy curve),
	// `alpha_x_painter_name`, and `alpha_y_painter_name` (inline GGX alpha
	// in (0, 1], registered IScalarPainter, or registered colour IPainter
	// carrying Blender perceptual roughness [0, 1] mapped to (0.01+0.99*r)^2).
	RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC = 6,
	// ABI v24 — RISE `diffuse_transmission_material`: thin two-sided diffuse
	// reflection + diffuse transmission (ShaderNodeBsdfTranslucent).
	// Reads `diffuse_painter_name` (reflectance IPainter or NULL/"none") and
	// `tau_painter_name` (transmittance IPainter or NULL/"none").
	RISE_BLENDER_MATERIAL_DIFFUSE_TRANSMISSION = 7,
	// ABI v24 — RISE `orennayar_material` with `model = "energy_preserving"`
	// (EON, linear roughness in [0, 1]).  Reads `diffuse_painter_name`
	// (reflectance IPainter) and `roughness_painter_name` (inline numeric
	// literal, IScalarPainter, or registered colour IPainter).
	RISE_BLENDER_MATERIAL_OREN_NAYAR_EON = 8
};

// Which of `hair_material`'s three mutually-exclusive colour tiers a
// hair material binds (ABI v9).  RISE's `hair_material` chunk requires
// EXACTLY ONE, and `IJob::AddHairMaterial` enforces that at call time
// by taking "none" for every unbound tier -- so this tag selects which
// of the fields below the bridge reads and which it passes as "none".
// Mirrors the exporter's `HairMaterialData.tier` string
// ("melanin" / "sigma_a" / "color").
enum rise_blender_hair_tier {
	RISE_BLENDER_HAIR_TIER_MELANIN = 0,	// eumelanin + pheomelanin concentrations (Tier 1)
	RISE_BLENDER_HAIR_TIER_SIGMA_A = 1,	// direct absorption RGB (Tier 2)
	RISE_BLENDER_HAIR_TIER_COLOR   = 2	// artist reflectance painter (Tier 3)
};

enum rise_blender_pixel_filter {
	RISE_BLENDER_PIXEL_FILTER_NONE = 0,
	RISE_BLENDER_PIXEL_FILTER_BOX = 1,
	RISE_BLENDER_PIXEL_FILTER_TENT = 2,
	RISE_BLENDER_PIXEL_FILTER_GAUSSIAN = 3,
	RISE_BLENDER_PIXEL_FILTER_MITCHELL = 4,
	RISE_BLENDER_PIXEL_FILTER_CATMULL_ROM = 5,
	RISE_BLENDER_PIXEL_FILTER_CUBIC_BSPLINE = 6,
	RISE_BLENDER_PIXEL_FILTER_BLACKMAN = 7
};

enum rise_blender_phase_type {
	RISE_BLENDER_PHASE_ISOTROPIC = 0,
	RISE_BLENDER_PHASE_HG = 1
};

enum rise_blender_medium_kind {
	RISE_BLENDER_MEDIUM_HOMOGENEOUS = 0,
	RISE_BLENDER_MEDIUM_HETEROGENEOUS_VDB = 1
};

enum rise_blender_oidn_quality {
	RISE_BLENDER_OIDN_QUALITY_AUTO = 0,
	RISE_BLENDER_OIDN_QUALITY_HIGH = 1,
	RISE_BLENDER_OIDN_QUALITY_BALANCED = 2,
	RISE_BLENDER_OIDN_QUALITY_FAST = 3
};

enum rise_blender_oidn_device {
	RISE_BLENDER_OIDN_DEVICE_AUTO = 0,
	RISE_BLENDER_OIDN_DEVICE_CPU = 1,
	RISE_BLENDER_OIDN_DEVICE_GPU = 2
};

enum rise_blender_oidn_prefilter {
	RISE_BLENDER_OIDN_PREFILTER_FAST = 0,
	RISE_BLENDER_OIDN_PREFILTER_ACCURATE = 1
};

enum rise_blender_sms_seeding {
	RISE_BLENDER_SMS_SEEDING_SNELL = 0,
	RISE_BLENDER_SMS_SEEDING_UNIFORM = 1
};

enum rise_blender_path_guiding_sampling {
	RISE_BLENDER_PG_ONE_SAMPLE_MIS = 0,
	RISE_BLENDER_PG_RIS = 1
};

// Rasterizer / integrator selection.  Matches the Mac/Windows GUI
// dropdown; the legacy bridge `use_path_tracing` boolean is now
// derived from this enum for back-compat (kept for v4 ABI parity
// — v5 callers should set `rasterizer_kind` directly).
//
//  PIXELPEL     — Legacy IRasterizer with shader-op chain (no PT).
//                 Cheapest direct-only rasterizer; no SMS, no MIS,
//                 no bidirectional connections.  Useful for fast
//                 viewport-quality previews.
//  PT_PEL       — Pure path tracing (RGB).  Default since the bridge
//                 first shipped.  Owns NEE / MIS / SMS / direct +
//                 indirect in one integrator.
//  PT_SPECTRAL  — Spectral path tracing (Hero Wavelength Sampling).
//                 Use for dispersion / wavelength-dependent IORs.
//  BDPT_PEL     — Bidirectional path tracing (RGB).  Beats PT on
//                 indirect lighting through small openings (church
//                 windows, glass-block corridors).
//  BDPT_SPECTRAL— Spectral BDPT.
//  VCM_PEL      — Vertex Connection & Merging (RGB).  Adds photon
//                 merging on top of BDPT — handles caustics and
//                 "through glass" cases (water-with-pebbles, glass
//                 spheres) that BDPT can't connect.
//  VCM_SPECTRAL — Spectral VCM.
//  MLT_PEL      — Metropolis Light Transport / PSSMLT (RGB).
//                 Best on scenes with very small light sources or
//                 hard-to-find caustics; mutates entire paths via
//                 Markov chains.
//  MLT_SPECTRAL — Spectral MLT.
enum rise_blender_rasterizer_kind {
	RISE_BLENDER_RASTERIZER_PIXELPEL      = 0,
	RISE_BLENDER_RASTERIZER_PT_PEL        = 1,
	RISE_BLENDER_RASTERIZER_PT_SPECTRAL   = 2,
	RISE_BLENDER_RASTERIZER_BDPT_PEL      = 3,
	RISE_BLENDER_RASTERIZER_BDPT_SPECTRAL = 4,
	RISE_BLENDER_RASTERIZER_VCM_PEL       = 5,
	RISE_BLENDER_RASTERIZER_VCM_SPECTRAL  = 6,
	RISE_BLENDER_RASTERIZER_MLT_PEL       = 7,
	RISE_BLENDER_RASTERIZER_MLT_SPECTRAL  = 8,
	RISE_BLENDER_RASTERIZER_AUTO_PEL       = 9,
	RISE_BLENDER_RASTERIZER_AUTO_SPECTRAL  = 10
};

typedef struct rise_blender_mix_child {
	// Registered child material name, or NULL / "" / "none" for a black absorber leaf.
	const char* material_name;
	// Inline numeric literal, registered IScalarPainter name, or registered
	// IPainter name (wrapped via channel R in PainterChannelScalarPainter).
	const char* weight_painter_name;
	// Optional per-leaf modifier name (NULL / "" / "none" = no modifier).
	const char* modifier_name;
} rise_blender_mix_child;

typedef struct rise_blender_mesh_attribute {
	// Attribute name referenced by `mesh_attr3("...")` / `mesh_attr_alpha("...")`.
	const char* name;
	// Linear RGBA floats in triangle-corner order (`tri * 3 + k`), length `num_corners * 4`.
	const float* rgba;
	// Must equal `mesh.num_triangles * 3`.
	uint32_t num_corners;
} rise_blender_mesh_attribute;

typedef struct rise_blender_camera {
	int projection_type;
	float location[3];
	float forward[3];
	float up[3];
	float fov_y_radians;
	float ortho_scale;
	uint32_t width;
	uint32_t height;
	float pixel_aspect;
	float shift_x;
	float shift_y;
	// ABI v7 — realistic-camera fields, mirroring Blender's
	// `camera.data` Cycles surface.  When `use_dof` is non-zero the
	// bridge dispatches to AddThinlensCamera with the full optical
	// model; when zero (and `iso` is also zero) the existing pinhole
	// path is taken bit-identically to v6.  Setting `iso > 0` enables
	// the photographic-EV pipeline (Landing 5 of the cameras
	// roadmap) on the pinhole path too — `fstop` is then used for
	// the EV computation but no aperture-disc DOF is simulated.
	//
	// All distances are in Blender's scene units; `scene_unit_meters`
	// is the global "Unit Scale" from the Blender scene's unit
	// settings (e.g. 1.0 for metres, 0.001 for millimetres) so RISE
	// can convert focal/sensor (mm) to scene-units consistently.
	float focal_length_mm;	// camera.data.lens
	float sensor_width_mm;	// camera.data.sensor_width
	float sensor_height_mm;	// camera.data.sensor_height (only used when sensor_fit_vertical != 0)
	int   sensor_fit_vertical;	// 0 = AUTO/HORIZONTAL→use sensor_width; 1 = VERTICAL→use sensor_height.  Mirrors Blender's `camera.data.sensor_fit`.
	int   use_dof;			// camera.data.dof.use_dof — 0 = pinhole, non-zero = thinlens
	float fstop;			// camera.data.dof.aperture_fstop
	float focus_distance;	// camera.data.dof.focus_distance (scene units)
	int   aperture_blades;	// camera.data.dof.aperture_blades — 0 = circular disc, >=3 = polygon
	float aperture_rotation_radians;	// camera.data.dof.aperture_rotation
	float aperture_ratio;	// camera.data.dof.aperture_ratio (1.0 = circular, anamorphic squeeze)
	float iso;			// RISE-specific photographic ISO; 0 = disabled (default).  When > 0, requires `fstop > 0` and an exposure > 0; computes ISO-12232 EV that stacks into LDR outputs.  Cycles has no native ISO concept — exposed via an add-on property.
	float scene_unit_meters;	// bpy.context.scene.unit_settings.scale_length — metres per scene unit
	// ABI v23 — Planar near-clip distance (Blender camera.data.clip_start) in
	// scene units; 0 = disabled (default).  Appended at tail of rise_blender_camera.
	float clip_start;
} rise_blender_camera;

typedef struct rise_blender_painter {
	const char* name;
	int kind;
	float color[3];
	const char* path;
	int color_space;
	int filter_type;
	int lowmemory;
	float scale[3];
	float shift[3];
	const char* painter_a_name;
	const char* painter_b_name;
	const char* mask_painter_name;
	// UV-transform painter (kind = RISE_BLENDER_PAINTER_UV_TRANSFORM):
	// the source painter is `painter_a_name`; sampling happens at
	//   u' =  cos(rot) * scale_u * u + sin(rot) * scale_v * v + ofs_u
	//   v' = -sin(rot) * scale_u * u + cos(rot) * scale_v * v + ofs_v
	// (matches RISE's UVTransformPainter, which itself follows the
	// KHR_texture_transform sign convention — positive rotation
	// rotates the IMAGE clockwise).  Unused / left zero by every
	// other painter kind.
	float uv_offset_u;
	float uv_offset_v;
	float uv_rotation;
	float uv_scale_u;
	float uv_scale_v;
	// ABI v19 — Expression painter (kind = RISE_BLENDER_PAINTER_EXPRESSION):
	// NUL-terminated RISE expression source string.  Optional leading
	// newline-delimited `def <var> <expr>` lines are passed as `defs` to
	// `Job::AddExpressionPainter`; the single non-empty non-`def` line is
	// the root expression.  Unused / NULL for all other painter kinds.
	const char* expression;
	// ABI v23 — Texture address wrap mode (`RISE::eRasterWrapMode`:
	// 0 = ClampToEdge [legacy default], 1 = Repeat, 2 = MirroredRepeat).
	// Applied to both U and V axes on texture painters (PNG/JPEG/TIFF/EXR/HDR).
	int wrap_mode;
} rise_blender_painter;

typedef struct rise_blender_modifier {
	const char* name;
	int kind;
	const char* source_painter_name;
	float scale;
	float window;
	// ABI v11.  RISE_BLENDER_MODIFIER_BUMP only: when non-zero, the bridge
	// builds the bump through `RISE_API_CreateBumpMapModifierEx`'s
	// normalizeGradient=true form (`scale' = -scale`) instead of
	// `IJob::AddBumpMapModifier`'s legacy window-coupled fold
	// (`scale' = -scale*2*window`).  Without this, `scale` is not a
	// tilt amplitude on its own -- it is one that couples to `window`,
	// so lowering `window` (as the fix that shrank the exported Bump
	// node's half-step from 1.0 to 0.005 did, see exporter.py's
	// `_build_bump_modifier`) silently shrinks the delivered tilt by the
	// same factor unless this is set.  Ignored by
	// RISE_BLENDER_MODIFIER_NORMAL_MAP.  Appended at the end so every
	// field above keeps its v10 offset.
	int normalize;
	// ABI v23 — RISE_BLENDER_MODIFIER_STACK / RISE_BLENDER_MODIFIER_BLEND fields.
	const char* const* stack_member_names;
	uint32_t num_stack_members;
	const char* blend_a_name;
	const char* blend_b_name;
	const char* blend_weight_painter_name;
} rise_blender_modifier;

typedef struct rise_blender_material {
	const char* name;
	int model;
	// Lambert / GGX / Dielectric slots
	const char* diffuse_painter_name;
	const char* specular_painter_name;
	const char* alpha_x_painter_name;
	const char* alpha_y_painter_name;
	const char* ior_painter_name;
	const char* extinction_painter_name;
	const char* tau_painter_name;
	const char* scatter_painter_name;
	const char* emission_painter_name;
	int double_sided;
	// PBR Metallic-Roughness slots (KHR_materials core + KHR_materials_anisotropy)
	const char* base_color_painter_name;
	const char* metallic_painter_name;
	const char* roughness_painter_name;
	const char* specular_factor_painter_name;       // NULL = "1.0"
	const char* specular_color_painter_name;        // NULL = "none" (untinted dielectric F0)
	const char* anisotropy_factor_painter_name;     // NULL = "0.0"
	const char* anisotropy_rotation_painter_name;   // NULL = "0.0"
	double emissive_scale;
	// ABI v12 (DL-18, docs/DEBT_LEDGER.md; source heading
	// CLOTH_FABRIC_DESIGN.md §15 item 13).  PBR_METALLIC_ROUGHNESS
	// ONLY: Principled BSDF's Sheen Weight x Sheen Tint pre-multiplied
	// into one colour painter (matching how KHR_materials_sheen's own
	// `sheenColorFactor` already combines both -- see
	// GLTFSceneImporter.cpp's identical KHR_materials_sheen handling,
	// which this mapping mirrors).  When set (non-NULL, non-empty), the
	// bridge registers the PBR material under an INTERMEDIATE name
	// (`<name>::pbrbase`) and wraps it in a `fabric_material` sheen
	// layer registered under the requested `name` -- the same
	// intermediate-name mechanism GLTFSceneImporter.cpp's
	// `pbrRegisterName` uses.  NULL / empty = no sheen, and the PBR
	// material registers directly under `name` exactly as it did before
	// this field existed (bit-identical to a pre-v12 payload).
	const char* sheen_color_painter_name;
	// Charlie alpha (`fabric_material`'s `sheen_roughness`, an
	// IScalarPainter-typed slot -- docs/ISCALARPAINTER_REFACTOR.md --
	// clamped to [0.04, 1] at render time).  Numeric fallback used
	// when `sheen_roughness_texture_painter_name` is NULL/empty.
	// Ignored when `sheen_color_painter_name` is unset.
	double sheen_roughness;
	// Set ONLY when Blender's Sheen Roughness input is texture-driven:
	// the NAME of an already-registered COLOUR painter.  The bridge
	// wraps it into an IScalarPainter view (channel R) via
	// RISE_API_CreatePainterChannelScalarPainter before handing it to
	// AddFabricMaterial -- the same v10 texture-exception pattern
	// `beta_m_texture_painter_name` / `beta_n_texture_painter_name` /
	// `ior_texture_painter_name` use above.  NULL/empty = use the
	// numeric `sheen_roughness` field (the common case).
	const char* sheen_roughness_texture_painter_name;

	// ABI v13 (DL-186, docs/DEBT_LEDGER.md; source heading DL-151's own
	// sibling audit).  PBR_METALLIC_ROUGHNESS ONLY: Principled BSDF's
	// Coat layer -> a `coated_material` wrap, exactly the
	// `sheen_color_painter_name` gating pattern above.  `coat_weight`
	// (or its texture) <= 0 (and no texture set) = no coat, bit-
	// identical to a pre-v13 payload.  `coat_weight`/`coat_roughness`
	// are numeric fallbacks; the `*_texture_painter_name` fields, when
	// non-NULL/non-empty, name an ordinary already-registered COLOUR
	// painter that the bridge wraps into an IScalarPainter channel-R
	// view via RISE_API_CreatePainterChannelScalarPainter -- the same
	// v12 texture-exception mechanism `sheen_roughness_texture_-
	// painter_name` uses (`resolve_material_scalar_slot`).
	// `coat_roughness` is Blender's PERCEPTUAL roughness [0,1]; the
	// bridge SQUARES it into a GGX alpha before calling
	// AddCoatedMaterial, matching GLTFSceneImporter.cpp's
	// KHR_materials_clearcoat `clearcoat_roughness_factor^2`
	// convention (`coated_material`'s own `coat_roughness` slot is a
	// GGX alpha, not a perceptual roughness).  `coat_tint_painter_name`
	// is a colour painter name; NULL/empty = untinted (AddCoatedMaterial's
	// own "none" sentinel).  `coat_ior` is a plain numeric IOR (>= 1),
	// socket-default only -- Blender rarely textures this input and
	// `coated_material`'s own `coat_ior` slot is not texture-driven.
	//
	// LAYERING WITH SHEEN (documented decision --
	// docs/BLENDER_MATERIAL_TRANSLATION.md "Coat and Subsurface",
	// UPDATED 2026-09-27): a material with BOTH Coat Weight > 0 and
	// Sheen contributing COMPOSES the coat OVER the fabric (sheen)
	// result, exactly as GLTFSceneImporter.cpp's own (also updated)
	// KHR_materials_clearcoat + KHR_materials_sheen combination now
	// decides -- DL-23 (docs/DEBT_LEDGER.md, closed 2026-09-14) lifted
	// `coated_material`'s substrate-allowlist refusal of a
	// `FabricMaterial`, so the coat DOES wrap on top of sheen now (the
	// reverse order, coat-under-sheen, is still not attempted).
	// Neither the native layer nor `exporter.py` warns for this
	// combination any more.
	const char* coat_weight_texture_painter_name;
	double coat_weight;
	const char* coat_tint_painter_name;
	const char* coat_roughness_texture_painter_name;
	double coat_roughness;
	double coat_ior;

	// ABI v13 (DL-186).  RANDOMWALK_SSS ONLY (see that model's own
	// comment above `rise_blender_material_model`): Principled BSDF's
	// Subsurface inputs, already converted by exporter.py into
	// `randomwalk_sss_material`'s physical-scalar slots.
	// `subsurface_absorption`/`subsurface_scattering` are ALREADY-
	// CONVERTED inline "r g b" numeric literals (Job.cpp's
	// ResolveScalarPainterArg parses a 3-number literal into a per-
	// channel IScalarPainter with no colourspace/JH-uplift path -- the
	// physical-scalar pipe, docs/ISCALARPAINTER_REFACTOR.md).
	// exporter.py performs the Radius/Scale/base-colour -> sigma_a/
	// sigma_s conversion (a single-scattering-albedo approximation,
	// NOT PBRT's/Blender's own photon-beam-diffusion inversion --
	// documented limitation, docs/BLENDER_MATERIAL_TRANSLATION.md
	// "Subsurface") because it already holds the raw (untextured)
	// base-colour triple that conversion needs -- a textured base
	// colour with Subsurface Weight > 0 falls back to the socket's
	// default colour for THIS conversion only, with a warning (the
	// RandomWalkSSS surface itself has no base-colour texture slot
	// regardless).  `subsurface_ior` is a plain numeric IOR for the
	// walk (Blender's own "Subsurface IOR" socket, default 1.4).
	// `subsurface_g` is Blender's "Subsurface Anisotropy" socket
	// (HG asymmetry, default 0).  `subsurface_roughness` reuses the
	// material's ordinary specular Roughness value for the walk's
	// boundary Fresnel roughness slot -- Blender has no separate
	// SSS-boundary-roughness concept.  SIBLING-AUDIT NOTE (ABI v13
	// review P1, alongside the `coat_roughness` squaring fix): this
	// field has NO texture-driven counterpart at all in this ABI, so
	// the numeric-vs-texture divergence that hit `coat_roughness`
	// cannot occur here -- and unlike that slot, no squaring belongs
	// on the BRIDGE side regardless, because `SubSurfaceScatteringBSDF`
	// / `SubSurfaceScatteringSPF` already square this value into a GGX
	// alpha THEMSELVES, uniformly, for any caller (`alpha =
	// roughness^2`, see those headers) -- squaring it again here would
	// be a double-square.  `sheen_roughness_texture_painter_name`
	// (this struct's v12 sibling, above) was ALSO audited: Charlie
	// alpha is never squared from a perceptual value on either its
	// numeric or texture path, so it needed no fix either.  Hair's own
	// `beta_m`/`beta_n` scalar-texture slots (`resolve_hair_scalar_-
	// slot`, rise_blender_bridge.cpp) were checked too: the Chiang
	// hair BCSDF consumes them directly with no squaring anywhere, on
	// either path.
	const char* subsurface_absorption;
	const char* subsurface_scattering;
	double subsurface_ior;
	double subsurface_g;
	double subsurface_roughness;

	// ABI v14 (DL-192, docs/DEBT_LEDGER.md; source heading DL-186's own
	// sibling audit).  PBR_METALLIC_ROUGHNESS ONLY, and only consumed
	// in the `hasCoat && !hasSheen` branch (a coat wrap over sheen is
	// skipped entirely, so its normal has nothing to attach to):
	// Principled BSDF's "Coat Normal" socket, an already-registered
	// COLOUR painter (a Normal Map node, textured -- RGB [0,1] encoding
	// a tangent-space vector, the same `normal_map_modifier` convention
	// the object-level `modifier_name` field's normal map already
	// uses).  Applied ONLY to the coat's own GGX reflection lobe --
	// the substrate keeps its own (possibly separately normal-mapped)
	// shading normal unchanged.  NULL/empty (the default) = no
	// perturbation, bit-identical to a pre-v14 payload.
	// `coat_normal_scale` is the xy multiplier (glTF
	// `normalTexture.scale`'s analogue; Blender's Normal Map node
	// "Strength" slider binds here); ignored when
	// `coat_normal_painter_name` is unset, and -- matching `coat_ior`'s
	// own `> 0.0 ? : default` convention immediately above -- a
	// non-positive value falls back to 1.0 rather than the (rare,
	// legitimately flat) 0.0, since a memset-zero test/exporter struct
	// cannot distinguish "unset" from a genuine 0.
	const char* coat_normal_painter_name;
	double coat_normal_scale;

	// ABI v14: Principled Alpha becomes scalar material coverage (DL-214).
	// OPAQUE ignores alpha; CLIP is MASK at alpha_threshold; BLEND/HASHED
	// are stochastic coverage. A registered RGBA painter supplies linear A,
	// replacing the unlinked numeric Alpha socket value. Legacy and modern transport
	// share the same intersection-time semantics; ABI layout is unchanged.
	double alpha;
	const char* alpha_texture_painter_name;
	int alpha_mode;
	double alpha_threshold;

	// ABI v18: Principled "Thin Film Thickness" (nm) / "Thin Film IOR"
	// (Blender 4.2+).  `thin_film_thickness <= 0` = no film, bit-identical
	// to a v17 payload; a non-positive thin_film_ior falls back to 1.33
	// (Blender's socket default).  The exporter drops films at or below
	// Cycles' 0.1 nm cutoff before they reach this struct.
	//   PBR_METALLIC_ROUGHNESS: the base is built as a `ggx_material` in
	//     `thinfilm` Fresnel mode instead of the PBR painter graph:
	//     - thin_film_conductor == 0: substrate = thin_film_dielectric_ior
	//       (k = 0; the exporter passes Cycles' Specular-IOR-Level-adjusted
	//       index); diffuse = base color; the film reflectance is tinted by
	//       `specular_color_painter_name` (Specular Tint; the EXPORTER
	//       clamps it to [0, 1] -- a direct caller passing a tint above 1
	//       makes the interface reflectance exceed 1 at grazing angles).
	//     - thin_film_conductor != 0: a metal.  For every wavelength the
	//       bridge uplifts thin_film_metal_f0 (Base Color) and
	//       thin_film_metal_tint (Specular Tint) to reflectance spectra and
	//       applies Cycles' Gulbrandsen estimate per wavelength (tint
	//       clamped to 1, g saturated, as Cycles does), giving n(lambda),
	//       k(lambda) painters; diffuse black, tint white.  Cycles takes the
	//       film/substrate reflectance magnitude from its F82 model and only
	//       the phase from (n, k); RISE uses the exact conductor Fresnel of
	//       (n, k), so the two agree at normal incidence only.
	//   DIELECTRIC: a one-layer AR coating (n = thin_film_ior, k = 0).
	//   Other models ignore the film.
	double thin_film_thickness;
	double thin_film_ior;
	int thin_film_conductor;
	double thin_film_dielectric_ior;
	double thin_film_metal_f0[3];
	double thin_film_metal_tint[3];

	// ABI v18: Principled transmission dispersion (Blender 5.3 / OpenPBR
	// 1.1.1) as the EFFECTIVE Abbe number V_d = abbe / scale.  DIELECTRIC
	// only: `ior_painter_name` must then be a numeric literal n_d, which
	// becomes a Cauchy curve n(lambda) = A + B / lambda^2 with
	// n(587.6 nm) = n_d and (n_d - 1) / (n(486.1) - n(656.3)) = V_d.
	// <= 0 = no dispersion.
	double dispersion_abbe;

	// ABI v21 — RISE_BLENDER_MATERIAL_MIX (`mix_material`).  Appended at the
	// end so every v1..v20 field keeps its exact offset.
	// Note: for RISE_BLENDER_MATERIAL_DIELECTRIC, `tau_painter_name` also now
	// accepts a registered IPainter name (wrapped in PainterRGBScalarPainter)
	// in addition to inline `"r g b"` literals and IScalarPainter names.
	const rise_blender_mix_child* mix_children;
	uint32_t num_mix_children;
	const char* mix_passthrough_painter_name;
} rise_blender_material;

typedef struct rise_blender_mesh {
	const char* name;
	const float* vertices;
	const float* normals;
	const float* uvs;
	const uint32_t* vertex_indices;
	const uint32_t* normal_indices;
	const uint32_t* uv_indices;
	uint32_t num_vertices;
	uint32_t num_normals;
	uint32_t num_uvs;
	uint32_t num_triangles;
	int double_sided;
	int use_face_normals;
	// ABI v15: xyz/sign per triangle corner, absent = legacy UV basis.
	const float* tangent_attribute;
	uint32_t num_tangents;
	// ABI v16: 0 global UV/Mikk tangent; 1 independent shader direction.
	uint32_t tangent_is_shader_direction;
	// ABI v21: named per-corner RGBA attributes for `mesh_attr3` /
	// `mesh_attr_alpha`.  Appended at the end so every v1..v20 field
	// keeps its exact offset.
	const rise_blender_mesh_attribute* named_attributes;
	uint32_t num_named_attributes;
} rise_blender_mesh;

typedef struct rise_blender_object {
	const char* name;
	const char* geometry_name;
	// A registered material, or "none" for NO material (as the scene parser
	// reads `material none`; not the job's built-in null material).
	const char* material_name;
	float transform[16];
	int casts_shadows;
	int receives_shadows;
	int visible;
	const char* modifier_name;
	const char* interior_medium_name;
	// ABI v14 (DL-193, docs/DEBT_LEDGER.md): the name of an
	// already-registered `advanced_shader` (via `IJob::AddAdvancedShader`,
	// the SAME per-material `[Emission +, DirectLighting +, alpha =]`
	// chain `GLTFSceneImporter.cpp`'s `WireAlphaShader` builds) to bind to
	// this object instead of the renderer's default per-rasterizer
	// shader -- mirrors `IJob::AddObject`'s own `shaderName` parameter,
	// which the bridge always passed NULL before this row.  NULL/empty
	// (the default) = no override, bit-identical to a pre-v14 payload.
	// Set by the exporter per-object from the bound material's resolved
	// alpha shader name (computed once per material, since the shader
	// itself is registered at material-add time, not per-object).
	const char* shader_name;
	// ABI v20 — Per-object Cycles Object Info attributes (forwarded to
	// `IObjectPriv::SetObjectInfo` for `osl_object_color()`,
	// `osl_object_alpha()`, `osl_object_index()`, `osl_object_random()`).
	// Appended at the end so every field above keeps its v19 offset.
	float object_color[4];
	float object_index;
	float object_random;
	// ABI v23 — Per-particle-instance random in [0, 1] (`osl_particle_random()`,
	// 0.0 for non-particle objects).  Appended at tail of rise_blender_object.
	float particle_random;
} rise_blender_object;

typedef struct rise_blender_light {
	const char* name;
	int type;
	float color[3];
	float intensity;
	float position[3];
	float direction[3];
	float spot_size;
	float spot_blend;
} rise_blender_light;

typedef struct rise_blender_medium {
	const char* name;
	int kind;
	float sigma_a[3];
	float sigma_s[3];
	float emission[3];
	int phase_type;
	float phase_g;
	const char* source_filepath;
	const char* source_grid_name;
	float bbox_min[3];
	float bbox_max[3];
} rise_blender_medium;

// A Chiang et al. 2016 hair BCSDF (`hair_material`), ABI v10.
//
// WHY MOST SCALAR SLOTS ARE NUMBERS AND `color` IS A PAINTER NAME.
// Every other material struct here references painters BY NAME, because
// `IJob` has an entry point that registers an `IPainter` under a name
// (`Add*Painter`) and the material factories resolve those names.  Hair
// is split: `color` really is an `IPainter` slot, so it keeps the usual
// painter-name reference and full texture support.  But `sigma_a`,
// `eumelanin`, `pheomelanin`, `beta_m`, `beta_n`, `alpha` and `ior` are
// `IScalarPainter` slots (the physical-scalar pipe -- no JH spectral
// uplift; see docs/ISCALARPAINTER_REFACTOR.md), and passing a
// bridge-registered `IPainter` name straight into one of them is not
// "close enough": `Job::AddHairMaterial` diagnoses it as "bound to an
// IPainter chunk" and fails the material.  Those slots accept an inline
// numeric literal, which is what the `float` fields below carry.
//
// WHAT v10 ADDS.  `Job::AddHairMaterial` resolves each scalar slot by
// consulting the job's IScalarPainterManager FIRST and only then
// parsing the string as a number, so a NAME does work there -- provided
// something is registered under it as an `IScalarPainter`.  v10 lets
// the bridge register one: the three `*_texture_painter_name` fields
// below each name an ORDINARY colour painter from
// `rise_blender_scene.painters`, and `add_hair_material` wraps it in a
// PainterChannelScalarPainter (channel R, scale 1, bias 0 -- the same
// wrapper, and the same default channel, that the scene language's
// `scalar_painter { painter <name> }` chunk builds), registers the
// wrapper under a derived name, and passes THAT name to
// `AddHairMaterial`.  A texture-driven Roughness / Radial Roughness /
// IOR therefore reaches the renderer as a real spatially-varying value.
// Empty / NULL -- the overwhelmingly common case -- means "use the
// numeric field", and costs no extra indirection.
//
// STILL NUMERIC-ONLY, deliberately: `sigma_a`, `eumelanin`,
// `pheomelanin` and `alpha_degrees`.  A melanin or absorption image
// would need a defined concentration-per-texel convention RISE does not
// have (roughness and IOR maps are already read as literal physical
// values, which is what makes them safe to wire through), and Blender's
// `Offset` socket is never texture-sampled by the exporter at all.
typedef struct rise_blender_hair_material {
	const char* name;
	int tier;						// rise_blender_hair_tier -- selects which colour fields below are read
	// TIER_COLOR only.  A painter registered in rise_blender_scene.painters.
	const char* color_painter_name;
	// TIER_SIGMA_A only.  Per-channel absorption; passed as an inline "r g b".
	float sigma_a[3];
	// TIER_MELANIN only.  Concentrations, NOT Blender's [0,1] Melanin
	// slider -- the add-on already applies Cycles' own log remap
	// (hair_material_math.melanin_to_eumelanin_pheomelanin).
	float eumelanin;
	float pheomelanin;
	// TIER_MELANIN only.  Non-zero applies the bridge's per-pigment
	// Blender-parity rescale to the two concentrations above; see
	// kEumelaninBlenderParityScale in rise_blender_bridge.cpp and the
	// coefficient table in docs/BLENDER_MATERIAL_TRANSLATION.md's hair
	// section.  The add-on marshals this as 1 (parity is the default).
	int apply_melanin_parity_rescale;
	// Shared across all three tiers.  `alpha_degrees` is the cuticle
	// scale tilt in DEGREES (Blender's Offset socket is radians; the
	// exporter converts).
	float beta_m;
	float beta_n;
	float alpha_degrees;
	float ior;
	// OPTIONAL, APPENDED in v10 (every v9 field keeps its offset).
	// Each names an ordinary COLOUR painter in
	// rise_blender_scene.painters whose R channel drives the matching
	// scalar slot spatially; empty / NULL means "use the numeric field
	// above".  A name the job cannot resolve is NON-FATAL: the bridge
	// records a warning and falls back to the number for that ONE slot,
	// leaving the rest of the material intact.  See add_hair_material().
	const char* beta_m_texture_painter_name;
	const char* beta_n_texture_painter_name;
	const char* ior_texture_painter_name;
} rise_blender_hair_material;

// One imported groom: a `.hair` file (Cem Yuksel format) plus the same
// object/transform/material binding a mesh object gets.  The bridge
// registers the geometry via IJob::AddHairGeometryFromFile and then
// creates the object through the identical AddObject + transform path
// `rise_blender_object` takes -- see add_hair_object().
//
// NON-FATAL BY DESIGN: a missing / unreadable / corrupt `.hair` file,
// an unresolvable material, or a non-positive width multiplier skips
// that ONE groom, reports through rise_blender_render_result.warnings,
// and lets the rest of the frame render.
typedef struct rise_blender_hair_object {
	const char* name;
	const char* file_path;		// path to the .hair file, resolved against $RISE_MEDIA_PATH by the loader
	const char* material_name;	// names an entry in rise_blender_scene.hair_materials
	float transform[16];		// row-major, same convention as rise_blender_object.transform
	float width_root_scale;		// MULTIPLIER on the file's thickness at each strand's first point; must be > 0
	float width_tip_scale;		// MULTIPLIER at each strand's last point; must be > 0
	int casts_shadows;
	int receives_shadows;
	int visible;
} rise_blender_hair_object;

typedef struct rise_blender_render_settings {
	uint32_t width;
	uint32_t height;
	uint32_t pixel_samples;
	uint32_t light_samples;
	uint32_t max_recursion;
	int use_path_tracing;
	int choose_one_light;
	int show_lights;

	// SMS — Specular Manifold Sampling (Zeltner 2020 + RISE extensions)
	int sms_enabled;
	uint32_t sms_max_iterations;
	float sms_threshold;
	uint32_t sms_max_chain_depth;
	int sms_biased;
	uint32_t sms_bernoulli_trials;
	uint32_t sms_multi_trials;
	uint32_t sms_photon_count;
	uint32_t sms_max_photon_seeds;
	int sms_two_stage;
	int sms_use_levenberg_marquardt;
	uint32_t sms_seeding_mode;     // rise_blender_sms_seeding
	uint32_t sms_target_bounces;
	// ABI v17: extended SMS (`sms_extended`, SMSConfig::extended).  Non-zero
	// selects the reference estimators of docs/SMS_EXTENDED_DESIGN.md.
	int sms_extended;

	// Adaptive sampling
	uint32_t adaptive_max_samples;
	float adaptive_threshold;
	int adaptive_show_map;

	// Path guiding (OpenPGL)
	int path_guiding_enabled;
	uint32_t path_guiding_training_iterations;
	uint32_t path_guiding_training_spp;
	int path_guiding_combine_training;
	int path_guiding_online;
	uint32_t path_guiding_warmup_iterations;
	float path_guiding_alpha;
	int path_guiding_learned_alpha;
	uint32_t path_guiding_max_depth;
	uint32_t path_guiding_max_light_depth;
	uint32_t path_guiding_sampling_type;
	uint32_t path_guiding_ris_candidates;

	// Stability — clamping, RR, bounce limits, light BVH, optimal MIS
	float stability_direct_clamp;
	float stability_indirect_clamp;
	float stability_filter_glossy;
	uint32_t stability_rr_min_depth;
	float stability_rr_threshold;
	uint32_t stability_max_diffuse_bounce;
	uint32_t stability_max_glossy_bounce;
	uint32_t stability_max_transmission_bounce;
	uint32_t stability_max_translucent_bounce;
	uint32_t stability_max_volume_bounce;
	int stability_use_light_bvh;
	int stability_optimal_mis;
	uint32_t stability_optimal_mis_training_iterations;
	uint32_t stability_optimal_mis_tile_size;

	// OIDN — denoiser quality / device / prefilter mode
	int oidn_denoise;
	uint32_t oidn_quality;         // rise_blender_oidn_quality
	uint32_t oidn_device;          // rise_blender_oidn_device
	uint32_t oidn_prefilter;       // rise_blender_oidn_prefilter

	// Progressive multi-pass rendering
	int progressive_enabled;
	uint32_t progressive_samples_per_pass;

	// Sampler — Morton-indexed Sobol (blue-noise error distribution)
	int use_zsobol;

	// Pixel reconstruction filter — anti-aliasing kernel.  Default is
	// gaussian (1.5 px); "none" matches the pre-v4 behaviour.
	uint32_t pixel_filter;             // rise_blender_pixel_filter
	float pixel_filter_width;          // ignored when filter is gaussian / catmull-rom / cubic_bspline / mitchell
	float pixel_filter_param_a;        // gaussian: alpha decay (~2.0); mitchell: B; otherwise 0
	float pixel_filter_param_b;        // mitchell: C; otherwise 0

	const char* temporary_directory;

	// Rasterizer / integrator selection (ABI v5).  See
	// `rise_blender_rasterizer_kind`.  When set to anything other
	// than the legacy PIXELPEL / PT_PEL values, the bridge ignores
	// the `use_path_tracing` boolean above.
	uint32_t rasterizer_kind;          // rise_blender_rasterizer_kind

	// BDPT / VCM / MLT — maximum subpath depths.  Default of 0
	// instructs the bridge to fall back to `max_recursion`.
	uint32_t bidir_max_eye_depth;
	uint32_t bidir_max_light_depth;

	// VCM — photon merging radius (0 = scene-auto fallback) and
	// strategy toggles.  enable_vc + enable_vm both 0 disables VCM
	// entirely; use one to get pure BDPT or pure SPPM behaviour.
	float vcm_merge_radius;
	int vcm_enable_vc;
	int vcm_enable_vm;

	// MLT / PSSMLT — bootstrap / chain / mutation budget.  Defaults
	// (0) get rewritten to sensible production values inside the
	// bridge (n_bootstrap=10000, n_chains=8, mutations_per_pixel=
	// pixel_samples, large_step_prob=0.3).
	uint32_t mlt_bootstrap;
	uint32_t mlt_chains;
	uint32_t mlt_mutations_per_pixel;
	float mlt_large_step_prob;

	// ABI v19 — Render region (top-down inclusive RISE film coordinates)
	// and transparent film background (`scene.render.film_transparent`).
	// When `use_region` is non-zero and the active rasterizer honors regions,
	// only [region_left..region_right] x [region_top..region_bottom] is
	// rasterized.  When `film_transparent` is non-zero, primary camera rays
	// that miss all geometry yield transparent black (RGBA = 0,0,0,0) while
	// indirect lighting still sees the world radiance map.  Note: MLT does
	// not implement transparent background alpha, and primary-ray scattering
	// in an unbounded global medium without a surface hit is dropped because
	// RISE's straight-RGB film cannot represent non-zero RGB at alpha = 0.
	int use_region;
	uint32_t region_left;
	uint32_t region_top;
	uint32_t region_right;
	uint32_t region_bottom;
	int film_transparent;
	// ABI v26 — Bitmask of requested first-hit AOV render passes
	// (`RISE_BLENDER_AOV_*`).  0 = Combined only (zero overhead).
	uint32_t aov_mask;
} rise_blender_render_settings;

enum rise_blender_aov_flags {
	RISE_BLENDER_AOV_DEPTH  = 1u << 0,	// 1 float/pixel (hit distance, 1e10 on miss)
	RISE_BLENDER_AOV_NORMAL = 1u << 1,	// 3 floats/pixel (world-space unit normal XYZ)
	RISE_BLENDER_AOV_ALBEDO = 1u << 2	// 3 floats/pixel (linear RGB first-hit albedo)
};

typedef struct rise_blender_scene {
	const rise_blender_camera* camera;
	const rise_blender_painter* painters;
	const rise_blender_modifier* modifiers;
	const rise_blender_material* materials;
	const rise_blender_mesh* meshes;
	const rise_blender_object* objects;
	const rise_blender_light* lights;
	const rise_blender_medium* mediums;
	uint32_t num_painters;
	uint32_t num_modifiers;
	uint32_t num_materials;
	uint32_t num_meshes;
	uint32_t num_objects;
	uint32_t num_lights;
	uint32_t num_mediums;
	float world_color[3];
	float world_strength;
	int use_world_ambient;
	const char* global_medium_name;
	// World HDRI / environment map (image-based lighting).  When
	// world_radiance_painter_name is non-null and non-empty, the
	// bridge installs it as the global RadianceMapConfig on the
	// rasterizer.  The painter itself must be registered in
	// rise_blender_scene.painters.
	const char* world_radiance_painter_name;
	float world_radiance_scale;
	float world_radiance_orientation[3];    // radians
	int world_radiance_is_background;
	// Hair / fur grooms (ABI v9).  APPENDED at the end of the struct on
	// purpose: every field above keeps its v8 offset.  Materials are
	// added before objects (an object names one of them).
	const rise_blender_hair_material* hair_materials;
	const rise_blender_hair_object* hair_objects;
	uint32_t num_hair_materials;
	uint32_t num_hair_objects;
} rise_blender_scene;

typedef struct rise_blender_capabilities {
	uint32_t api_version;
	int supports_oidn;
	int supports_path_guiding;
	int supports_vdb_volumes;
} rise_blender_capabilities;

typedef struct rise_blender_render_result {
	// RGBA value/byte counts use checked native size_t arithmetic. The ABI
	// has 32-bit dimensions but no 32-bit cap on the number of channels.
	float* rgba;
	uint32_t width;
	uint32_t height;
	// Auto-dispatcher resolution (ABI v8): when the active rasterizer is the
	// auto_rasterizer, is_auto=1 and these report the concrete integrator it
	// resolved to ("pt"/"bdpt"/"vcm") + the one-line reason.  Empty / 0 for a
	// normal rasterizer.
	int is_auto;
	char resolved_integrator[16];
	char resolve_reason[256];
	// NON-FATAL diagnostics from a render that otherwise SUCCEEDED
	// (ABI v9).  Newline-separated, always NUL-terminated, empty when
	// there is nothing to say.  Before v9 the bridge had exactly one
	// reporting channel -- `error_message`, read only when
	// rise_blender_render_scene returns 0 -- so anything that could not
	// justify killing the whole render had nowhere to go but the RISE
	// log file.  Hair needs the other half of that: one groom with a
	// bad `.hair` path must not abort a frame the rest of the scene
	// rendered fine.  bridge.py surfaces these as Blender WARNING
	// reports, the same place exporter warnings land.  Truncated (with
	// a trailing note) rather than grown; this is a report channel, not
	// a log.
	char warnings[2048];
	// ABI v26 — Optional first-hit AOV buffers populated when requested via
	// `settings->aov_mask`.  Allocated by the bridge and freed by
	// `rise_blender_free_render_result`.  NULL when not requested.
	float* aov_depth;	// width * height floats (1e10f on background miss)
	float* aov_normal;	// width * height * 3 floats (world XYZ unit normal)
	float* aov_albedo;	// width * height * 3 floats (linear RGB albedo)
} rise_blender_render_result;

typedef int (*rise_blender_progress_callback)(void* user_data, float progress, const char* title);

// ABI v22 — structured progress + ETA callback driven by RISE's
// RenderETAEstimator (the same estimator used by RISE-GUI).
typedef struct rise_blender_progress_info {
	float progress;            // [0, 1] monotonic phase fraction, or -1.0f if indeterminate
	double elapsed_seconds;    // elapsed seconds in current phase
	double remaining_seconds;  // estimated remaining seconds, or -1.0 while warming up / indeterminate
	int has_remaining;         // 1 when remaining_seconds is valid, 0 otherwise
	const char* title;         // normalized current phase title (always non-null)
} rise_blender_progress_info;

typedef int (*rise_blender_progress_info_callback)(
	void* user_data,
	const rise_blender_progress_info* info
);

typedef int (*rise_blender_image_callback)(
	void* user_data,
	const unsigned short* rgba16,
	uint32_t region_width,
	uint32_t region_height,
	uint32_t full_width,
	uint32_t full_height,
	uint32_t rc_top,
	uint32_t rc_left
);

RISE_BLENDER_EXPORT int rise_blender_api_version(void);

RISE_BLENDER_EXPORT int rise_blender_get_capabilities(
	rise_blender_capabilities* capabilities
);

RISE_BLENDER_EXPORT int rise_blender_render_scene(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	rise_blender_progress_callback progress_callback,
	rise_blender_image_callback image_callback,
	void* user_data,
	rise_blender_render_result* result,
	char* error_message,
	size_t error_message_size
);

RISE_BLENDER_EXPORT int rise_blender_render_scene_ex(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	rise_blender_progress_callback progress_callback,
	rise_blender_progress_info_callback progress_info_callback,
	rise_blender_image_callback image_callback,
	void* user_data,
	rise_blender_render_result* result,
	char* error_message,
	size_t error_message_size
);

RISE_BLENDER_EXPORT void rise_blender_free_render_result(rise_blender_render_result* result);

// ABI v27 — Interactive 3D Viewport session backed by RISE's shared
// InteractivePelRasterizer (`CreateInteractiveMaterialPreviewPipeline`).
// Builds the RISE scene & TLAS once in `create`, then renders arbitrary
// camera poses via `render` without re-exporting geometry or materials.
typedef struct rise_blender_viewport_session rise_blender_viewport_session;

RISE_BLENDER_EXPORT rise_blender_viewport_session* rise_blender_viewport_create(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	char* error_message,
	size_t error_message_size
);

RISE_BLENDER_EXPORT int rise_blender_viewport_render(
	rise_blender_viewport_session* session,
	const rise_blender_camera* camera,
	int use_polish,
	rise_blender_render_result* result,
	char* error_message,
	size_t error_message_size
);

// ABI v28 — Rigid per-object transform edits on a live viewport session, so
// dragging an object in the Rendered viewport does not re-export the scene.
// `names[i]` must name an object `create` registered (rise_blender_object
// .name); `matrices` holds `count` row-major 4x4 matrices, laid out exactly
// like rise_blender_object.transform.  Validated all-or-nothing: an unknown
// name or a non-finite matrix fails the call before any object changes.
// Returns 1 on success; 0 on failure with `error_message` set ("RISE engine
// busy ..." while anything else holds the engine -- a final render, an
// export, a material preview or another session's build -- retry later).
RISE_BLENDER_EXPORT int rise_blender_viewport_set_object_transforms(
	rise_blender_viewport_session* session,
	const char* const* names,
	const float* matrices,
	uint32_t count,
	char* error_message,
	size_t error_message_size
);

RISE_BLENDER_EXPORT void rise_blender_viewport_destroy(
	rise_blender_viewport_session* session
);

// ABI v28 — Write the scene as a native RISE ASCII SCENE 7 file at
// `scene_path`, built by the SAME translation a render runs (the bridge
// builds the job exactly as rise_blender_render_scene_ex does and records
// the scene-language chunk for every entity it registers).  Referenced
// files (textures, hair, volume slices) and generated ones (.risemesh
// meshes, .spd spectral curves) are written to `<stem>_assets/` beside the
// scene (staged, and moved into place only when the export succeeds) and
// referenced by absolute path; the image output is a PNG at
// `<scene folder>/rendered/<stem>`, full frame (a render region is not
// exported).  `<stem>` is the scene file's stem, sanitised to what a file
// name and scene token can hold, plus a short hash of the raw stem when
// sanitising changed it.  Names a scene token cannot hold are rewritten (reported).  Anything the
// scene language cannot carry exactly is reported, one per line, in
// `warnings` and in the RISE log (a list longer than `warnings_size` ends
// with a "further warnings omitted" note).  Returns 1 on success, 0 with
// `error_message` set otherwise.  Waits for the engine while anything else
// holds it (a render, a viewport build, frame or move, a material preview).
RISE_BLENDER_EXPORT int rise_blender_export_scene(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	const char* scene_path,
	char* warnings,
	size_t warnings_size,
	char* error_message,
	size_t error_message_size
);

RISE_BLENDER_EXPORT void rise_blender_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
