from __future__ import annotations

import ctypes
import os
import sys
import threading
from dataclasses import dataclass, field


_EXPECTED_API_VERSION = 28

AOV_DEPTH = 1 << 0
AOV_NORMAL = 1 << 1
AOV_ALBEDO = 1 << 2

# Hair colour tiers -- must match `enum rise_blender_hair_tier` in
# rise_blender_bridge.h.  The exporter's HairMaterialData.tier is the
# string form; this maps it onto the ABI's int.
HAIR_TIER_MELANIN = 0
HAIR_TIER_SIGMA_A = 1
HAIR_TIER_COLOR = 2

_HAIR_TIER_BY_NAME = {
    "melanin": HAIR_TIER_MELANIN,
    "sigma_a": HAIR_TIER_SIGMA_A,
    "color": HAIR_TIER_COLOR,
}


class BridgeError(RuntimeError):
    pass


class BridgeBusyError(BridgeError):
    """Raised when a non-blocking viewport call finds the RISE engine busy."""
    pass


@dataclass(frozen=True)
class BridgeCapabilities:
    api_version: int
    supports_oidn: bool
    supports_path_guiding: bool
    supports_vdb_volumes: bool


@dataclass
class RenderImage:
    width: int
    height: int
    rgba: list[float]
    # Auto-dispatcher resolution (ABI v8): set when the active rasterizer is
    # the auto_rasterizer.  resolved_integrator is "pt"/"bdpt"/"vcm"; reason is
    # the one-line dispatcher explanation.  Empty for a normal rasterizer.
    is_auto: bool = False
    resolved_integrator: str = ""
    resolve_reason: str = ""
    # ABI v9: non-fatal diagnostics from a render that still produced an
    # image (e.g. one groom whose .hair file went missing).  engine.py
    # reports these as Blender WARNINGs, alongside the exporter's own.
    warnings: list[str] = field(default_factory=list)
    # ABI v26: optional first-hit AOV planes (top-down row order).
    aov_depth: list[float] | None = None
    aov_normal: list[float] | None = None
    aov_albedo: list[float] | None = None


class _Camera(ctypes.Structure):
    _fields_ = [
        ("projection_type", ctypes.c_int),
        ("location", ctypes.c_float * 3),
        ("forward", ctypes.c_float * 3),
        ("up", ctypes.c_float * 3),
        ("fov_y_radians", ctypes.c_float),
        ("ortho_scale", ctypes.c_float),
        ("width", ctypes.c_uint32),
        ("height", ctypes.c_uint32),
        ("pixel_aspect", ctypes.c_float),
        ("shift_x", ctypes.c_float),
        ("shift_y", ctypes.c_float),
        # ABI v7 — realistic camera fields.  See bridge .h.
        ("focal_length_mm", ctypes.c_float),
        ("sensor_width_mm", ctypes.c_float),
        ("sensor_height_mm", ctypes.c_float),
        ("sensor_fit_vertical", ctypes.c_int),
        ("use_dof", ctypes.c_int),
        ("fstop", ctypes.c_float),
        ("focus_distance", ctypes.c_float),
        ("aperture_blades", ctypes.c_int),
        ("aperture_rotation_radians", ctypes.c_float),
        ("aperture_ratio", ctypes.c_float),
        ("iso", ctypes.c_float),
        ("scene_unit_meters", ctypes.c_float),
        # ABI v23 — planar near-clip distance (camera.data.clip_start).
        ("clip_start", ctypes.c_float),
    ]


class _Painter(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("kind", ctypes.c_int),
        ("color", ctypes.c_float * 3),
        ("path", ctypes.c_char_p),
        ("color_space", ctypes.c_int),
        ("filter_type", ctypes.c_int),
        ("lowmemory", ctypes.c_int),
        ("scale", ctypes.c_float * 3),
        ("shift", ctypes.c_float * 3),
        ("painter_a_name", ctypes.c_char_p),
        ("painter_b_name", ctypes.c_char_p),
        ("mask_painter_name", ctypes.c_char_p),
        # ABI v6 — UV-transform painter fields.  See bridge .h.
        ("uv_offset_u", ctypes.c_float),
        ("uv_offset_v", ctypes.c_float),
        ("uv_rotation", ctypes.c_float),
        ("uv_scale_u", ctypes.c_float),
        ("uv_scale_v", ctypes.c_float),
        # ABI v19 -- PAINTER_EXPRESSION; see bridge .h.
        ("expression", ctypes.c_char_p),
        # ABI v23 -- texture wrap mode (0=clamp, 1=repeat, 2=mirrored_repeat).
        ("wrap_mode", ctypes.c_int),
    ]


class _Modifier(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("kind", ctypes.c_int),
        ("source_painter_name", ctypes.c_char_p),
        ("scale", ctypes.c_float),
        ("window", ctypes.c_float),
        # ABI v11 -- MODIFIER_BUMP only; see bridge .h.
        ("normalize", ctypes.c_int),
        # ABI v23 -- MODIFIER_STACK / MODIFIER_BLEND; see bridge .h.
        ("stack_member_names", ctypes.POINTER(ctypes.c_char_p)),
        ("num_stack_members", ctypes.c_uint32),
        ("blend_a_name", ctypes.c_char_p),
        ("blend_b_name", ctypes.c_char_p),
        ("blend_weight_painter_name", ctypes.c_char_p),
    ]


class _MixChild(ctypes.Structure):
    _fields_ = [
        ("material_name", ctypes.c_char_p),
        ("weight_painter_name", ctypes.c_char_p),
        ("modifier_name", ctypes.c_char_p),
    ]


class _MeshAttribute(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("rgba", ctypes.POINTER(ctypes.c_float)),
        ("num_corners", ctypes.c_uint32),
    ]


class _Material(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("model", ctypes.c_int),
        ("diffuse_painter_name", ctypes.c_char_p),
        ("specular_painter_name", ctypes.c_char_p),
        ("alpha_x_painter_name", ctypes.c_char_p),
        ("alpha_y_painter_name", ctypes.c_char_p),
        ("ior_painter_name", ctypes.c_char_p),
        ("extinction_painter_name", ctypes.c_char_p),
        ("tau_painter_name", ctypes.c_char_p),
        ("scatter_painter_name", ctypes.c_char_p),
        ("emission_painter_name", ctypes.c_char_p),
        ("double_sided", ctypes.c_int),
        # PBR Metallic-Roughness slots
        ("base_color_painter_name", ctypes.c_char_p),
        ("metallic_painter_name", ctypes.c_char_p),
        ("roughness_painter_name", ctypes.c_char_p),
        ("specular_factor_painter_name", ctypes.c_char_p),
        ("specular_color_painter_name", ctypes.c_char_p),
        ("anisotropy_factor_painter_name", ctypes.c_char_p),
        ("anisotropy_rotation_painter_name", ctypes.c_char_p),
        ("emissive_scale", ctypes.c_double),
        # ABI v12 (DL-18, docs/DEBT_LEDGER.md; source heading
        # CLOTH_FABRIC_DESIGN.md §15 item 13) -- see rise_blender_bridge.h.
        ("sheen_color_painter_name", ctypes.c_char_p),
        ("sheen_roughness", ctypes.c_double),
        ("sheen_roughness_texture_painter_name", ctypes.c_char_p),
        # ABI v13 (DL-186, docs/DEBT_LEDGER.md) -- see rise_blender_bridge.h.
        ("coat_weight_texture_painter_name", ctypes.c_char_p),
        ("coat_weight", ctypes.c_double),
        ("coat_tint_painter_name", ctypes.c_char_p),
        ("coat_roughness_texture_painter_name", ctypes.c_char_p),
        ("coat_roughness", ctypes.c_double),
        ("coat_ior", ctypes.c_double),
        ("subsurface_absorption", ctypes.c_char_p),
        ("subsurface_scattering", ctypes.c_char_p),
        ("subsurface_ior", ctypes.c_double),
        ("subsurface_g", ctypes.c_double),
        ("subsurface_roughness", ctypes.c_double),
        # ABI v14 (DL-192, docs/DEBT_LEDGER.md) -- see rise_blender_bridge.h.
        ("coat_normal_painter_name", ctypes.c_char_p),
        ("coat_normal_scale", ctypes.c_double),
        # ABI v14 (DL-193, docs/DEBT_LEDGER.md) -- see rise_blender_bridge.h.
        ("alpha", ctypes.c_double),
        ("alpha_texture_painter_name", ctypes.c_char_p),
        ("alpha_mode", ctypes.c_int),
        ("alpha_threshold", ctypes.c_double),
        # ABI v18: Principled thin film + transmission dispersion.
        ("thin_film_thickness", ctypes.c_double),
        ("thin_film_ior", ctypes.c_double),
        ("thin_film_conductor", ctypes.c_int),
        ("thin_film_dielectric_ior", ctypes.c_double),
        ("thin_film_metal_f0", ctypes.c_double * 3),
        ("thin_film_metal_tint", ctypes.c_double * 3),
        ("dispersion_abbe", ctypes.c_double),
        # ABI v21 -- RISE_BLENDER_MATERIAL_MIX (`mix_material`).
        ("mix_children", ctypes.POINTER(_MixChild)),
        ("num_mix_children", ctypes.c_uint32),
        ("mix_passthrough_painter_name", ctypes.c_char_p),
    ]


class _Mesh(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("vertices", ctypes.POINTER(ctypes.c_float)),
        ("normals", ctypes.POINTER(ctypes.c_float)),
        ("uvs", ctypes.POINTER(ctypes.c_float)),
        ("vertex_indices", ctypes.POINTER(ctypes.c_uint32)),
        ("normal_indices", ctypes.POINTER(ctypes.c_uint32)),
        ("uv_indices", ctypes.POINTER(ctypes.c_uint32)),
        ("num_vertices", ctypes.c_uint32),
        ("num_normals", ctypes.c_uint32),
        ("num_uvs", ctypes.c_uint32),
        ("num_triangles", ctypes.c_uint32),
        ("double_sided", ctypes.c_int),
        ("use_face_normals", ctypes.c_int),
        ("tangent_attribute", ctypes.POINTER(ctypes.c_float)),
        ("num_tangents", ctypes.c_uint32),
        ("tangent_is_shader_direction", ctypes.c_uint32),
        # ABI v21 -- named per-corner RGBA attributes for mesh_attr3 / mesh_attr_alpha.
        ("named_attributes", ctypes.POINTER(_MeshAttribute)),
        ("num_named_attributes", ctypes.c_uint32),
    ]


class _Object(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("geometry_name", ctypes.c_char_p),
        ("material_name", ctypes.c_char_p),
        ("transform", ctypes.c_float * 16),
        ("casts_shadows", ctypes.c_int),
        ("receives_shadows", ctypes.c_int),
        ("visible", ctypes.c_int),
        ("modifier_name", ctypes.c_char_p),
        ("interior_medium_name", ctypes.c_char_p),
        # ABI v14 (DL-193, docs/DEBT_LEDGER.md) -- see rise_blender_bridge.h.
        ("shader_name", ctypes.c_char_p),
        # ABI v20 -- per-object Cycles Object Info attributes.
        ("object_color", ctypes.c_float * 4),
        ("object_index", ctypes.c_float),
        ("object_random", ctypes.c_float),
        # ABI v23 -- per-particle-instance random (`osl_particle_random()`).
        ("particle_random", ctypes.c_float),
    ]


class _Light(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("type", ctypes.c_int),
        ("color", ctypes.c_float * 3),
        ("intensity", ctypes.c_float),
        ("position", ctypes.c_float * 3),
        ("direction", ctypes.c_float * 3),
        ("spot_size", ctypes.c_float),
        ("spot_blend", ctypes.c_float),
    ]


class _Medium(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("kind", ctypes.c_int),
        ("sigma_a", ctypes.c_float * 3),
        ("sigma_s", ctypes.c_float * 3),
        ("emission", ctypes.c_float * 3),
        ("phase_type", ctypes.c_int),
        ("phase_g", ctypes.c_float),
        ("source_filepath", ctypes.c_char_p),
        ("source_grid_name", ctypes.c_char_p),
        ("bbox_min", ctypes.c_float * 3),
        ("bbox_max", ctypes.c_float * 3),
    ]


class _HairMaterial(ctypes.Structure):
    # Must match `rise_blender_hair_material` in rise_blender_bridge.h,
    # field for field and in order.  Note the deliberate asymmetry with
    # _Material: only the `color` tier is a painter NAME (it is a real
    # IPainter slot on the RISE side); every other hair parameter is an
    # IScalarPainter slot, so the numbers travel directly and the native
    # side formats them as inline literals.
    #
    # ABI v10 carves out three exceptions, appended at the end: a
    # Roughness / Radial Roughness / IOR map CAN be sent, as the name of
    # an ordinary colour painter, and the native side wraps it into an
    # IScalarPainter (PainterChannelScalarPainter, channel R) registered
    # under a derived name before calling AddHairMaterial.  Empty / None
    # means "use the numeric field", which is the common case.
    # `sigma_a` / `eumelanin` / `pheomelanin` / `alpha_degrees` stay
    # numeric-only -- see the header's comment for why.
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("tier", ctypes.c_int),
        ("color_painter_name", ctypes.c_char_p),
        ("sigma_a", ctypes.c_float * 3),
        ("eumelanin", ctypes.c_float),
        ("pheomelanin", ctypes.c_float),
        ("apply_melanin_parity_rescale", ctypes.c_int),
        ("beta_m", ctypes.c_float),
        ("beta_n", ctypes.c_float),
        ("alpha_degrees", ctypes.c_float),
        ("ior", ctypes.c_float),
        ("beta_m_texture_painter_name", ctypes.c_char_p),
        ("beta_n_texture_painter_name", ctypes.c_char_p),
        ("ior_texture_painter_name", ctypes.c_char_p),
    ]


class _HairObject(ctypes.Structure):
    # Must match `rise_blender_hair_object` in rise_blender_bridge.h.
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("file_path", ctypes.c_char_p),
        ("material_name", ctypes.c_char_p),
        ("transform", ctypes.c_float * 16),
        ("width_root_scale", ctypes.c_float),
        ("width_tip_scale", ctypes.c_float),
        ("casts_shadows", ctypes.c_int),
        ("receives_shadows", ctypes.c_int),
        ("visible", ctypes.c_int),
    ]


class _RenderSettings(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_uint32),
        ("height", ctypes.c_uint32),
        ("pixel_samples", ctypes.c_uint32),
        ("light_samples", ctypes.c_uint32),
        ("max_recursion", ctypes.c_uint32),
        ("use_path_tracing", ctypes.c_int),
        ("choose_one_light", ctypes.c_int),
        ("show_lights", ctypes.c_int),
        ("sms_enabled", ctypes.c_int),
        ("sms_max_iterations", ctypes.c_uint32),
        ("sms_threshold", ctypes.c_float),
        ("sms_max_chain_depth", ctypes.c_uint32),
        ("sms_biased", ctypes.c_int),
        ("sms_bernoulli_trials", ctypes.c_uint32),
        ("sms_multi_trials", ctypes.c_uint32),
        ("sms_photon_count", ctypes.c_uint32),
        ("sms_max_photon_seeds", ctypes.c_uint32),
        ("sms_two_stage", ctypes.c_int),
        ("sms_use_levenberg_marquardt", ctypes.c_int),
        ("sms_seeding_mode", ctypes.c_uint32),
        ("sms_target_bounces", ctypes.c_uint32),
        ("sms_extended", ctypes.c_int),  # ABI v17
        ("adaptive_max_samples", ctypes.c_uint32),
        ("adaptive_threshold", ctypes.c_float),
        ("adaptive_show_map", ctypes.c_int),
        ("path_guiding_enabled", ctypes.c_int),
        ("path_guiding_training_iterations", ctypes.c_uint32),
        ("path_guiding_training_spp", ctypes.c_uint32),
        ("path_guiding_combine_training", ctypes.c_int),
        ("path_guiding_online", ctypes.c_int),
        ("path_guiding_warmup_iterations", ctypes.c_uint32),
        ("path_guiding_alpha", ctypes.c_float),
        ("path_guiding_learned_alpha", ctypes.c_int),
        ("path_guiding_max_depth", ctypes.c_uint32),
        ("path_guiding_max_light_depth", ctypes.c_uint32),
        ("path_guiding_sampling_type", ctypes.c_uint32),
        ("path_guiding_ris_candidates", ctypes.c_uint32),
        ("stability_direct_clamp", ctypes.c_float),
        ("stability_indirect_clamp", ctypes.c_float),
        ("stability_filter_glossy", ctypes.c_float),
        ("stability_rr_min_depth", ctypes.c_uint32),
        ("stability_rr_threshold", ctypes.c_float),
        ("stability_max_diffuse_bounce", ctypes.c_uint32),
        ("stability_max_glossy_bounce", ctypes.c_uint32),
        ("stability_max_transmission_bounce", ctypes.c_uint32),
        ("stability_max_translucent_bounce", ctypes.c_uint32),
        ("stability_max_volume_bounce", ctypes.c_uint32),
        ("stability_use_light_bvh", ctypes.c_int),
        ("stability_optimal_mis", ctypes.c_int),
        ("stability_optimal_mis_training_iterations", ctypes.c_uint32),
        ("stability_optimal_mis_tile_size", ctypes.c_uint32),
        ("oidn_denoise", ctypes.c_int),
        ("oidn_quality", ctypes.c_uint32),
        ("oidn_device", ctypes.c_uint32),
        ("oidn_prefilter", ctypes.c_uint32),
        ("progressive_enabled", ctypes.c_int),
        ("progressive_samples_per_pass", ctypes.c_uint32),
        ("use_zsobol", ctypes.c_int),
        ("pixel_filter", ctypes.c_uint32),
        ("pixel_filter_width", ctypes.c_float),
        ("pixel_filter_param_a", ctypes.c_float),
        ("pixel_filter_param_b", ctypes.c_float),
        ("temporary_directory", ctypes.c_char_p),
        # ABI v5 — rasterizer-type selector + per-rasterizer config.
        ("rasterizer_kind", ctypes.c_uint32),
        ("bidir_max_eye_depth", ctypes.c_uint32),
        ("bidir_max_light_depth", ctypes.c_uint32),
        ("vcm_merge_radius", ctypes.c_float),
        ("vcm_enable_vc", ctypes.c_int),
        ("vcm_enable_vm", ctypes.c_int),
        ("mlt_bootstrap", ctypes.c_uint32),
        ("mlt_chains", ctypes.c_uint32),
        ("mlt_mutations_per_pixel", ctypes.c_uint32),
        ("mlt_large_step_prob", ctypes.c_float),
        # ABI v19 -- render region (top-down inclusive) and transparent film.
        ("use_region", ctypes.c_int),
        ("region_left", ctypes.c_uint32),
        ("region_top", ctypes.c_uint32),
        ("region_right", ctypes.c_uint32),
        ("region_bottom", ctypes.c_uint32),
        ("film_transparent", ctypes.c_int),
        # ABI v26 -- bitmask of requested first-hit AOV passes.
        ("aov_mask", ctypes.c_uint32),
    ]


class _Scene(ctypes.Structure):
    _fields_ = [
        ("camera", ctypes.POINTER(_Camera)),
        ("painters", ctypes.POINTER(_Painter)),
        ("modifiers", ctypes.POINTER(_Modifier)),
        ("materials", ctypes.POINTER(_Material)),
        ("meshes", ctypes.POINTER(_Mesh)),
        ("objects", ctypes.POINTER(_Object)),
        ("lights", ctypes.POINTER(_Light)),
        ("mediums", ctypes.POINTER(_Medium)),
        ("num_painters", ctypes.c_uint32),
        ("num_modifiers", ctypes.c_uint32),
        ("num_materials", ctypes.c_uint32),
        ("num_meshes", ctypes.c_uint32),
        ("num_objects", ctypes.c_uint32),
        ("num_lights", ctypes.c_uint32),
        ("num_mediums", ctypes.c_uint32),
        ("world_color", ctypes.c_float * 3),
        ("world_strength", ctypes.c_float),
        ("use_world_ambient", ctypes.c_int),
        ("global_medium_name", ctypes.c_char_p),
        ("world_radiance_painter_name", ctypes.c_char_p),
        ("world_radiance_scale", ctypes.c_float),
        ("world_radiance_orientation", ctypes.c_float * 3),
        ("world_radiance_is_background", ctypes.c_int),
        # ABI v9 — hair/fur grooms, appended at the end of the struct
        # so every field above keeps its v8 offset.
        ("hair_materials", ctypes.POINTER(_HairMaterial)),
        ("hair_objects", ctypes.POINTER(_HairObject)),
        ("num_hair_materials", ctypes.c_uint32),
        ("num_hair_objects", ctypes.c_uint32),
    ]


class _Capabilities(ctypes.Structure):
    _fields_ = [
        ("api_version", ctypes.c_uint32),
        ("supports_oidn", ctypes.c_int),
        ("supports_path_guiding", ctypes.c_int),
        ("supports_vdb_volumes", ctypes.c_int),
    ]


class _RenderResult(ctypes.Structure):
    _fields_ = [
        ("rgba", ctypes.POINTER(ctypes.c_float)),
        ("width", ctypes.c_uint32),
        ("height", ctypes.c_uint32),
        # ABI v8 — auto-dispatcher resolution (must match rise_blender_render_result)
        ("is_auto", ctypes.c_int),
        ("resolved_integrator", ctypes.c_char * 16),
        ("resolve_reason", ctypes.c_char * 256),
        # ABI v9 — newline-separated non-fatal warnings from a render
        # that still succeeded.
        ("warnings", ctypes.c_char * 2048),
        # ABI v26 — optional first-hit AOV planes.
        ("aov_depth", ctypes.POINTER(ctypes.c_float)),
        ("aov_normal", ctypes.POINTER(ctypes.c_float)),
        ("aov_albedo", ctypes.POINTER(ctypes.c_float)),
    ]


class _ProgressInfo(ctypes.Structure):
    _fields_ = [
        ("progress", ctypes.c_float),
        ("elapsed_seconds", ctypes.c_double),
        ("remaining_seconds", ctypes.c_double),
        ("has_remaining", ctypes.c_int),
        ("title", ctypes.c_char_p),
    ]


_PROGRESS_CALLBACK = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_float, ctypes.c_char_p)
_PROGRESS_INFO_CALLBACK = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(_ProgressInfo))
_IMAGE_CALLBACK = ctypes.CFUNCTYPE(
    ctypes.c_int,
    ctypes.c_void_p,
    ctypes.POINTER(ctypes.c_uint16),
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.c_uint32,
)

_LOADED_LIBRARY = None
_LOADED_PATH = None
_LOADED_CAPABILITIES = None
_LIBRARY_LOCK = threading.RLock()


RASTERIZER_KIND_PIXELPEL = 0   # RISE_BLENDER_RASTERIZER_PIXELPEL
RASTERIZER_KIND_PT_PEL = 1     # RISE_BLENDER_RASTERIZER_PT_PEL


def resolve_rasterizer_selection(rasterizer_type, use_path_tracing) -> tuple[int, bool]:
    """Map the add-on's `rasterizer_type` enum + the back-compat
    `use_path_tracing` box to the ABI's (rasterizer_kind, use_path_tracing).

    The native bridge reads kind 0 (PIXELPEL) as the ABI-v4 "pick by the
    use_path_tracing boolean" value (rise_blender_bridge.cpp: kind 0 +
    use_path_tracing -> PT_PEL).  That boolean defaults to True and the
    panel does not draw it, so an EXPLICIT "Pixel Rasterizer [legacy]"
    choice used to render with the path tracer.  An explicit choice of
    kind 0 therefore sends use_path_tracing False, which makes the native
    side honour it.  Every other kind ignores the boolean natively, so it
    is passed through unchanged (and a .blend that never chose kind 0
    exports exactly as before).  ABI unchanged.
    """
    kind = int(rasterizer_type if rasterizer_type not in (None, "") else RASTERIZER_KIND_PT_PEL)
    if kind == RASTERIZER_KIND_PIXELPEL:
        return kind, False
    return kind, bool(use_path_tracing)


def _bridge_filenames():
    if sys.platform == "darwin":
        return ["rise_blender_bridge.dylib"]
    if os.name == "nt":
        return ["rise_blender_bridge.dll"]
    return ["rise_blender_bridge.so"]


def resolve_bridge_path(preferred_path: str | None = None) -> str:
    candidates = []

    env_path = os.environ.get("RISE_BLENDER_BRIDGE")
    if env_path:
        candidates.append(env_path)

    if preferred_path:
        candidates.append(preferred_path)

    search_dirs = []
    for base_dir in {
        os.path.dirname(__file__),
        os.path.dirname(os.path.realpath(__file__)),
    }:
        search_dirs.extend(
            [
                base_dir,
                os.path.join(base_dir, "native"),
                os.path.abspath(os.path.join(base_dir, "..", "..", "native")),
            ]
        )

    for filename in _bridge_filenames():
        for search_dir in search_dirs:
            candidates.append(os.path.join(search_dir, filename))

    for candidate in candidates:
        if candidate and os.path.exists(candidate):
            return os.path.abspath(candidate)

    raise BridgeError(
        "The RISE bridge library was not found. Build src/Blender/native and set the add-on Bridge Library path if needed."
    )


def _decode_error(error_buffer) -> str:
    return error_buffer.value.decode("utf-8", errors="replace").strip()


def bridge_status(preferred_path: str | None = None) -> tuple[str | None, str | None]:
    try:
        bridge_path = resolve_bridge_path(preferred_path)
        _load_library(preferred_path)
        return bridge_path, None
    except BridgeError as exc:
        return None, str(exc)


def _load_library(preferred_path: str | None = None):
    # The final-render thread, the viewport worker thread and the main thread
    # all reach this; the loaded-library globals must be set exactly once.
    with _LIBRARY_LOCK:
        return _load_library_locked(preferred_path)


def _load_library_locked(preferred_path: str | None):
    global _LOADED_LIBRARY, _LOADED_PATH, _LOADED_CAPABILITIES

    bridge_path = resolve_bridge_path(preferred_path)
    if _LOADED_LIBRARY is not None and _LOADED_PATH == bridge_path:
        return _LOADED_LIBRARY

    try:
        library = ctypes.CDLL(bridge_path)
    except OSError as exc:
        raise BridgeError(f"Failed to load the RISE bridge library at '{bridge_path}': {exc}") from exc

    library.rise_blender_api_version.argtypes = []
    library.rise_blender_api_version.restype = ctypes.c_int
    actual_version = int(library.rise_blender_api_version())
    if actual_version != _EXPECTED_API_VERSION:
        raise BridgeError(
            f"The RISE bridge ABI version at '{bridge_path}' is {actual_version}, but the Blender add-on expects {_EXPECTED_API_VERSION}. "
            "Rebuild src/Blender/native and reload the add-on."
        )

    library.rise_blender_get_capabilities.argtypes = [ctypes.POINTER(_Capabilities)]
    library.rise_blender_get_capabilities.restype = ctypes.c_int
    library.rise_blender_render_scene.argtypes = [
        ctypes.POINTER(_Scene),
        ctypes.POINTER(_RenderSettings),
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.POINTER(_RenderResult),
        ctypes.POINTER(ctypes.c_char),
        ctypes.c_size_t,
    ]
    library.rise_blender_render_scene.restype = ctypes.c_int
    library.rise_blender_render_scene_ex.argtypes = [
        ctypes.POINTER(_Scene),
        ctypes.POINTER(_RenderSettings),
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.POINTER(_RenderResult),
        ctypes.POINTER(ctypes.c_char),
        ctypes.c_size_t,
    ]
    library.rise_blender_render_scene_ex.restype = ctypes.c_int
    library.rise_blender_free_render_result.argtypes = [ctypes.POINTER(_RenderResult)]
    library.rise_blender_free_render_result.restype = None
    library.rise_blender_viewport_create.argtypes = [
        ctypes.POINTER(_Scene),
        ctypes.POINTER(_RenderSettings),
        ctypes.POINTER(ctypes.c_char),
        ctypes.c_size_t,
    ]
    library.rise_blender_viewport_create.restype = ctypes.c_void_p
    library.rise_blender_viewport_render.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(_Camera),
        ctypes.c_int,
        ctypes.POINTER(_RenderResult),
        ctypes.POINTER(ctypes.c_char),
        ctypes.c_size_t,
    ]
    library.rise_blender_viewport_render.restype = ctypes.c_int
    library.rise_blender_viewport_set_object_transforms.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_float),
        ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_char),
        ctypes.c_size_t,
    ]
    library.rise_blender_viewport_set_object_transforms.restype = ctypes.c_int
    library.rise_blender_viewport_destroy.argtypes = [ctypes.c_void_p]
    library.rise_blender_viewport_destroy.restype = None
    library.rise_blender_export_scene.argtypes = [
        ctypes.POINTER(_Scene),
        ctypes.POINTER(_RenderSettings),
        ctypes.c_char_p,
        ctypes.POINTER(ctypes.c_char),
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_char),
        ctypes.c_size_t,
    ]
    library.rise_blender_export_scene.restype = ctypes.c_int
    library.rise_blender_shutdown.argtypes = []
    library.rise_blender_shutdown.restype = None

    raw_capabilities = _Capabilities()
    if not library.rise_blender_get_capabilities(ctypes.byref(raw_capabilities)):
        raise BridgeError(f"The RISE bridge at '{bridge_path}' did not return capabilities.")

    _LOADED_LIBRARY = library
    _LOADED_PATH = bridge_path
    _LOADED_CAPABILITIES = BridgeCapabilities(
        api_version=int(raw_capabilities.api_version),
        supports_oidn=bool(raw_capabilities.supports_oidn),
        supports_path_guiding=bool(raw_capabilities.supports_path_guiding),
        supports_vdb_volumes=bool(raw_capabilities.supports_vdb_volumes),
    )
    return library


def get_capabilities(preferred_path: str | None = None) -> BridgeCapabilities:
    _load_library(preferred_path)
    return _LOADED_CAPABILITIES


class _SceneHandle:
    def __init__(self, scene, settings):
        self.keepalive = []
        self.camera = self._marshal_camera(scene.camera)
        self.painters = self._marshal_array(scene.painters, _Painter, self._marshal_painter)
        self.modifiers = self._marshal_array(scene.modifiers, _Modifier, self._marshal_modifier)
        self.materials = self._marshal_array(scene.materials, _Material, self._marshal_material)
        self.meshes = self._marshal_array(scene.meshes, _Mesh, self._marshal_mesh)
        self.objects = self._marshal_array(scene.objects, _Object, self._marshal_object)
        self.lights = self._marshal_array(scene.lights, _Light, self._marshal_light)
        self.mediums = self._marshal_array(scene.mediums, _Medium, self._marshal_medium)
        # ABI v9 — hair/fur.  `getattr` with an empty default keeps this
        # tolerant of a SceneData built by an older exporter module
        # during a live add-on reload, matching the pattern the v5/v6/v7
        # field additions above use.
        hair_materials = list(getattr(scene, "hair_materials", ()) or ())
        hair_objects = list(getattr(scene, "hair_objects", ()) or ())
        self.hair_materials = self._marshal_array(hair_materials, _HairMaterial, self._marshal_hair_material)
        self.hair_objects = self._marshal_array(hair_objects, _HairObject, self._marshal_hair_object)
        self.settings = self._marshal_settings(settings)

        self.scene = _Scene()
        self.scene.camera = ctypes.pointer(self.camera)
        self.scene.painters = self.painters
        self.scene.modifiers = self.modifiers
        self.scene.materials = self.materials
        self.scene.meshes = self.meshes
        self.scene.objects = self.objects
        self.scene.lights = self.lights
        self.scene.mediums = self.mediums
        self.scene.num_painters = len(scene.painters)
        self.scene.num_modifiers = len(scene.modifiers)
        self.scene.num_materials = len(scene.materials)
        self.scene.num_meshes = len(scene.meshes)
        self.scene.num_objects = len(scene.objects)
        self.scene.num_lights = len(scene.lights)
        self.scene.num_mediums = len(scene.mediums)
        self.scene.world_color = (ctypes.c_float * 3)(*scene.world_color)
        self.scene.world_strength = float(scene.world_strength)
        self.scene.use_world_ambient = int(scene.use_world_ambient)
        self.scene.global_medium_name = self._cstring(scene.global_medium_name)
        self.scene.world_radiance_painter_name = self._cstring(getattr(scene, "world_radiance_painter_name", None))
        self.scene.world_radiance_scale = float(getattr(scene, "world_radiance_scale", 1.0))
        radiance_orientation = getattr(scene, "world_radiance_orientation", (0.0, 0.0, 0.0))
        self.scene.world_radiance_orientation = (ctypes.c_float * 3)(*radiance_orientation)
        self.scene.world_radiance_is_background = int(getattr(scene, "world_radiance_is_background", 1))
        self.scene.hair_materials = self.hair_materials
        self.scene.hair_objects = self.hair_objects
        self.scene.num_hair_materials = len(hair_materials)
        self.scene.num_hair_objects = len(hair_objects)

    def _cstring(self, value: str | None):
        if value is None:
            return None
        buffer = ctypes.create_string_buffer(value.encode("utf-8"))
        self.keepalive.append(buffer)
        return ctypes.cast(buffer, ctypes.c_char_p)

    def _float_pointer(self, values):
        if not values:
            return None
        array_type = ctypes.c_float * len(values)
        array_value = array_type(*values)
        self.keepalive.append(array_value)
        return array_value

    def _uint_pointer(self, values):
        if not values:
            return None
        array_type = ctypes.c_uint32 * len(values)
        array_value = array_type(*values)
        self.keepalive.append(array_value)
        return array_value

    def _marshal_array(self, items, ctype, marshaller):
        if not items:
            return None
        array_type = ctype * len(items)
        array_value = array_type(*(marshaller(item) for item in items))
        self.keepalive.append(array_value)
        return array_value

    def _marshal_camera(self, camera):
        payload = _Camera()
        payload.projection_type = int(camera.projection_type)
        payload.location = (ctypes.c_float * 3)(*camera.location)
        payload.forward = (ctypes.c_float * 3)(*camera.forward)
        payload.up = (ctypes.c_float * 3)(*camera.up)
        payload.fov_y_radians = float(camera.fov_y_radians)
        payload.ortho_scale = float(camera.ortho_scale)
        payload.width = int(camera.width)
        payload.height = int(camera.height)
        payload.pixel_aspect = float(camera.pixel_aspect)
        payload.shift_x = float(camera.shift_x)
        payload.shift_y = float(camera.shift_y)
        # ABI v7 — realistic camera fields.  ``getattr`` with defaults
        # tolerates older CameraData instances that pre-date the bridge
        # upgrade so the marshalling stays robust under live add-on
        # reloads.  Defaults match the bridge ABI: zero / circular / no
        # DOF / scene_unit_meters=1.0.
        payload.focal_length_mm = float(getattr(camera, "focal_length_mm", 50.0))
        payload.sensor_width_mm = float(getattr(camera, "sensor_width_mm", 36.0))
        payload.sensor_height_mm = float(getattr(camera, "sensor_height_mm", 24.0))
        payload.sensor_fit_vertical = int(getattr(camera, "sensor_fit_vertical", 0))
        payload.use_dof = int(getattr(camera, "use_dof", 0))
        payload.fstop = float(getattr(camera, "fstop", 0.0))
        payload.focus_distance = float(getattr(camera, "focus_distance", 0.0))
        payload.aperture_blades = int(getattr(camera, "aperture_blades", 0))
        payload.aperture_rotation_radians = float(getattr(camera, "aperture_rotation_radians", 0.0))
        payload.aperture_ratio = float(getattr(camera, "aperture_ratio", 1.0))
        payload.iso = float(getattr(camera, "iso", 0.0))
        payload.scene_unit_meters = float(getattr(camera, "scene_unit_meters", 1.0))
        payload.clip_start = float(getattr(camera, "clip_start", 0.0))
        return payload

    def _marshal_painter(self, painter):
        payload = _Painter()
        payload.name = self._cstring(painter.name)
        payload.kind = int(painter.kind)
        payload.color = (ctypes.c_float * 3)(*painter.color)
        payload.path = self._cstring(painter.path or None)
        payload.color_space = int(painter.color_space)
        payload.filter_type = int(painter.filter_type)
        payload.lowmemory = int(painter.lowmemory)
        payload.scale = (ctypes.c_float * 3)(*painter.scale)
        payload.shift = (ctypes.c_float * 3)(*painter.shift)
        payload.painter_a_name = self._cstring(painter.painter_a_name)
        payload.painter_b_name = self._cstring(painter.painter_b_name)
        payload.mask_painter_name = self._cstring(painter.mask_painter_name)
        payload.uv_offset_u = float(getattr(painter, "uv_offset_u", 0.0))
        payload.uv_offset_v = float(getattr(painter, "uv_offset_v", 0.0))
        payload.uv_rotation = float(getattr(painter, "uv_rotation", 0.0))
        payload.uv_scale_u = float(getattr(painter, "uv_scale_u", 1.0))
        payload.uv_scale_v = float(getattr(painter, "uv_scale_v", 1.0))
        payload.expression = self._cstring(getattr(painter, "expression", None))
        payload.wrap_mode = int(getattr(painter, "wrap_mode", 0))
        return payload

    def _marshal_modifier(self, modifier):
        payload = _Modifier()
        payload.name = self._cstring(modifier.name)
        payload.kind = int(modifier.kind)
        payload.source_painter_name = self._cstring(modifier.source_painter_name)
        payload.scale = float(modifier.scale)
        payload.window = float(modifier.window)
        # ABI v11 -- `getattr` with a False default keeps this tolerant of a
        # ModifierData built by an older exporter module during a live
        # add-on reload, matching the v6/v9 field-addition pattern above.
        payload.normalize = int(bool(getattr(modifier, "normalize", False)))
        stack_members = tuple(getattr(modifier, "stack_member_names", ()) or ())
        if stack_members:
            arr_t = ctypes.c_char_p * len(stack_members)
            arr = arr_t(*(self._cstring(m) for m in stack_members))
            self.keepalive.append(arr)
            payload.stack_member_names = arr
            payload.num_stack_members = len(stack_members)
        else:
            payload.stack_member_names = None
            payload.num_stack_members = 0
        payload.blend_a_name = self._cstring(getattr(modifier, "blend_a_name", None))
        payload.blend_b_name = self._cstring(getattr(modifier, "blend_b_name", None))
        payload.blend_weight_painter_name = self._cstring(getattr(modifier, "blend_weight_painter_name", None))
        return payload

    def _marshal_material(self, material):
        payload = _Material()
        payload.name = self._cstring(material.name)
        payload.model = int(material.model)
        payload.diffuse_painter_name = self._cstring(material.diffuse_painter_name)
        payload.specular_painter_name = self._cstring(material.specular_painter_name)
        payload.alpha_x_painter_name = self._cstring(material.alpha_x_painter_name)
        payload.alpha_y_painter_name = self._cstring(material.alpha_y_painter_name)
        payload.ior_painter_name = self._cstring(material.ior_painter_name)
        payload.extinction_painter_name = self._cstring(material.extinction_painter_name)
        payload.tau_painter_name = self._cstring(material.tau_painter_name)
        payload.scatter_painter_name = self._cstring(material.scatter_painter_name)
        payload.emission_painter_name = self._cstring(material.emission_painter_name)
        payload.double_sided = int(material.double_sided)
        payload.base_color_painter_name = self._cstring(getattr(material, "base_color_painter_name", None))
        payload.metallic_painter_name = self._cstring(getattr(material, "metallic_painter_name", None))
        payload.roughness_painter_name = self._cstring(getattr(material, "roughness_painter_name", None))
        payload.specular_factor_painter_name = self._cstring(getattr(material, "specular_factor_painter_name", None))
        payload.specular_color_painter_name = self._cstring(getattr(material, "specular_color_painter_name", None))
        payload.anisotropy_factor_painter_name = self._cstring(getattr(material, "anisotropy_factor_painter_name", None))
        payload.anisotropy_rotation_painter_name = self._cstring(getattr(material, "anisotropy_rotation_painter_name", None))
        payload.emissive_scale = float(getattr(material, "emissive_scale", 0.0))
        # ABI v12 -- `getattr` with a None/0.0 default keeps this tolerant
        # of a MaterialData built by an older exporter module during a
        # live add-on reload, matching the v10/v11 field-addition pattern
        # above (DL-18, docs/DEBT_LEDGER.md).
        payload.sheen_color_painter_name = self._cstring(getattr(material, "sheen_color_painter_name", None))
        payload.sheen_roughness = float(getattr(material, "sheen_roughness", 0.0))
        payload.sheen_roughness_texture_painter_name = self._cstring(
            getattr(material, "sheen_roughness_texture_painter_name", None)
        )
        # ABI v13 -- same `getattr` tolerance pattern as v10/v11/v12
        # above (DL-186, docs/DEBT_LEDGER.md).
        payload.coat_weight_texture_painter_name = self._cstring(
            getattr(material, "coat_weight_texture_painter_name", None)
        )
        payload.coat_weight = float(getattr(material, "coat_weight", 0.0))
        payload.coat_tint_painter_name = self._cstring(getattr(material, "coat_tint_painter_name", None))
        payload.coat_roughness_texture_painter_name = self._cstring(
            getattr(material, "coat_roughness_texture_painter_name", None)
        )
        payload.coat_roughness = float(getattr(material, "coat_roughness", 0.03))
        payload.coat_ior = float(getattr(material, "coat_ior", 1.5))
        payload.subsurface_absorption = self._cstring(getattr(material, "subsurface_absorption", None))
        payload.subsurface_scattering = self._cstring(getattr(material, "subsurface_scattering", None))
        payload.subsurface_ior = float(getattr(material, "subsurface_ior", 1.4))
        payload.subsurface_g = float(getattr(material, "subsurface_g", 0.0))
        payload.subsurface_roughness = float(getattr(material, "subsurface_roughness", 0.0))
        # ABI v14 -- same `getattr` tolerance pattern as v10-v13 above
        # (DL-192/DL-193, docs/DEBT_LEDGER.md).
        payload.coat_normal_painter_name = self._cstring(getattr(material, "coat_normal_painter_name", None))
        payload.coat_normal_scale = float(getattr(material, "coat_normal_scale", 1.0))
        payload.alpha = float(getattr(material, "alpha", 1.0))
        payload.alpha_texture_painter_name = self._cstring(getattr(material, "alpha_texture_painter_name", None))
        payload.alpha_mode = int(getattr(material, "alpha_mode", 0))
        payload.alpha_threshold = float(getattr(material, "alpha_threshold", 0.5))
        # ABI v18 -- same `getattr` tolerance pattern as v10-v14 above.
        payload.thin_film_thickness = float(getattr(material, "thin_film_thickness", 0.0))
        payload.thin_film_ior = float(getattr(material, "thin_film_ior", 1.33))
        payload.thin_film_conductor = int(bool(getattr(material, "thin_film_conductor", False)))
        payload.thin_film_dielectric_ior = float(getattr(material, "thin_film_dielectric_ior", 1.5))
        for attribute in ("thin_film_metal_f0", "thin_film_metal_tint"):
            values = tuple(getattr(material, attribute, (1.0, 1.0, 1.0)))
            setattr(payload, attribute, (ctypes.c_double * 3)(*(float(v) for v in values[:3])))
        payload.dispersion_abbe = float(getattr(material, "dispersion_abbe", 0.0))
        # ABI v21 -- RISE_BLENDER_MATERIAL_MIX (`mix_material`).
        mix_children = list(getattr(material, "mix_children", ()) or ())
        if mix_children:
            child_array = self._marshal_array(mix_children, _MixChild, self._marshal_mix_child)
            payload.mix_children = child_array
            payload.num_mix_children = len(mix_children)
        else:
            payload.mix_children = None
            payload.num_mix_children = 0
        payload.mix_passthrough_painter_name = self._cstring(
            getattr(material, "mix_passthrough_painter_name", None)
        )
        return payload

    def _marshal_mix_child(self, child):
        payload = _MixChild()
        payload.material_name = self._cstring(getattr(child, "material_name", None))
        payload.weight_painter_name = self._cstring(getattr(child, "weight_painter_name", None))
        payload.modifier_name = self._cstring(getattr(child, "modifier_name", None))
        return payload

    def _marshal_mesh_attribute(self, attr):
        payload = _MeshAttribute()
        name = getattr(attr, "name", None)
        payload.name = self._cstring(name)
        rgba = getattr(attr, "rgba", ()) or ()
        if len(rgba) % 4 != 0:
            raise BridgeError(
                f"Mesh attribute '{name or ''}' rgba length ({len(rgba)}) must be a multiple of 4."
            )
        payload.rgba = self._float_pointer(rgba)
        payload.num_corners = len(rgba) // 4
        return payload

    def _marshal_mesh(self, mesh):
        payload = _Mesh()
        payload.name = self._cstring(mesh.name)
        payload.vertices = self._float_pointer(mesh.vertices)
        payload.normals = self._float_pointer(mesh.normals)
        payload.uvs = self._float_pointer(mesh.uvs)
        payload.vertex_indices = self._uint_pointer(mesh.vertex_indices)
        payload.normal_indices = self._uint_pointer(mesh.normal_indices)
        payload.uv_indices = self._uint_pointer(mesh.uv_indices)
        payload.num_vertices = int(mesh.num_vertices)
        payload.num_normals = int(mesh.num_normals)
        payload.num_uvs = int(mesh.num_uvs)
        payload.num_triangles = int(mesh.num_triangles)
        payload.double_sided = int(mesh.double_sided)
        payload.use_face_normals = int(mesh.use_face_normals)
        tangents = getattr(mesh, "tangent_attribute", [])
        payload.tangent_attribute = self._float_pointer(tangents)
        payload.num_tangents = len(tangents) // 4
        payload.tangent_is_shader_direction = int(getattr(mesh, "tangent_is_shader_direction", False))
        # ABI v21 -- named per-corner RGBA attributes.
        named_attrs = list(getattr(mesh, "named_attributes", ()) or ())
        if named_attrs:
            attr_array = self._marshal_array(named_attrs, _MeshAttribute, self._marshal_mesh_attribute)
            payload.named_attributes = attr_array
            payload.num_named_attributes = len(named_attrs)
        else:
            payload.named_attributes = None
            payload.num_named_attributes = 0
        return payload

    def _marshal_object(self, obj):
        payload = _Object()
        payload.name = self._cstring(obj.name)
        payload.geometry_name = self._cstring(obj.geometry_name)
        payload.material_name = self._cstring(obj.material_name)
        payload.transform = (ctypes.c_float * 16)(*obj.transform)
        payload.casts_shadows = int(obj.casts_shadows)
        payload.receives_shadows = int(obj.receives_shadows)
        payload.visible = int(obj.visible)
        payload.modifier_name = self._cstring(obj.modifier_name)
        payload.interior_medium_name = self._cstring(obj.interior_medium_name)
        # ABI v14 -- same `getattr` tolerance pattern as above (DL-193).
        payload.shader_name = self._cstring(getattr(obj, "shader_name", None))
        # ABI v20 -- per-object Cycles Object Info attributes.
        obj_color = tuple(getattr(obj, "object_color", (1.0, 1.0, 1.0, 1.0)))
        if len(obj_color) < 4:
            obj_color = obj_color + (1.0,) * (4 - len(obj_color))
        payload.object_color = (ctypes.c_float * 4)(*(float(v) for v in obj_color[:4]))
        payload.object_index = float(getattr(obj, "object_index", 0.0))
        payload.object_random = float(getattr(obj, "object_random", 0.0))
        payload.particle_random = float(getattr(obj, "particle_random", 0.0))
        return payload

    def _marshal_light(self, light):
        payload = _Light()
        payload.name = self._cstring(light.name)
        payload.type = int(light.type)
        payload.color = (ctypes.c_float * 3)(*light.color)
        payload.intensity = float(light.intensity)
        payload.position = (ctypes.c_float * 3)(*light.position)
        payload.direction = (ctypes.c_float * 3)(*light.direction)
        payload.spot_size = float(light.spot_size)
        payload.spot_blend = float(light.spot_blend)
        return payload

    def _marshal_medium(self, medium):
        payload = _Medium()
        payload.name = self._cstring(medium.name)
        payload.kind = int(medium.kind)
        payload.sigma_a = (ctypes.c_float * 3)(*medium.sigma_a)
        payload.sigma_s = (ctypes.c_float * 3)(*medium.sigma_s)
        payload.emission = (ctypes.c_float * 3)(*medium.emission)
        payload.phase_type = int(medium.phase_type)
        payload.phase_g = float(medium.phase_g)
        payload.source_filepath = self._cstring(medium.source_filepath or None)
        payload.source_grid_name = self._cstring(medium.source_grid_name or None)
        payload.bbox_min = (ctypes.c_float * 3)(*medium.bbox_min)
        payload.bbox_max = (ctypes.c_float * 3)(*medium.bbox_max)
        return payload

    def _marshal_hair_material(self, material):
        payload = _HairMaterial()
        payload.name = self._cstring(material.name)
        tier_name = str(getattr(material, "tier", "melanin")).lower()
        if tier_name not in _HAIR_TIER_BY_NAME:
            # An unknown tier string can only come from an exporter /
            # bridge version skew.  Send it through as an out-of-range
            # int rather than guessing a tier: the native side then
            # skips that one material with a named warning instead of
            # silently rendering the wrong colour model.
            payload.tier = -1
        else:
            payload.tier = _HAIR_TIER_BY_NAME[tier_name]
        payload.color_painter_name = self._cstring(getattr(material, "color_painter_name", None))
        payload.sigma_a = (ctypes.c_float * 3)(*getattr(material, "sigma_a", (0.0, 0.0, 0.0)))
        payload.eumelanin = float(getattr(material, "eumelanin", 0.0))
        payload.pheomelanin = float(getattr(material, "pheomelanin", 0.0))
        # Blender-visual-parity rescale of the two melanin
        # concentrations, applied natively.  ON unless the material
        # explicitly opts out -- see the constant block in
        # rise_blender_bridge.cpp and the hair section of
        # docs/BLENDER_MATERIAL_TRANSLATION.md.
        payload.apply_melanin_parity_rescale = int(
            bool(getattr(material, "apply_melanin_parity_rescale", True))
        )
        payload.beta_m = float(getattr(material, "beta_m", 0.3))
        payload.beta_n = float(getattr(material, "beta_n", 0.3))
        payload.alpha_degrees = float(getattr(material, "alpha_degrees", 2.0))
        payload.ior = float(getattr(material, "ior", 1.55))
        # ABI v10 -- optional texture drivers for three of the scalar
        # slots.  `_cstring(None)` is a NULL pointer, which the native
        # side reads as "no texture bound, use the number above"; the
        # exporter only sets these when a real texture chain resolved.
        payload.beta_m_texture_painter_name = self._cstring(
            getattr(material, "beta_m_texture_painter_name", None)
        )
        payload.beta_n_texture_painter_name = self._cstring(
            getattr(material, "beta_n_texture_painter_name", None)
        )
        payload.ior_texture_painter_name = self._cstring(
            getattr(material, "ior_texture_painter_name", None)
        )
        return payload

    def _marshal_hair_object(self, obj):
        payload = _HairObject()
        payload.name = self._cstring(obj.name)
        payload.file_path = self._cstring(obj.file_path)
        payload.material_name = self._cstring(obj.material_name)
        payload.transform = (ctypes.c_float * 16)(*obj.transform)
        payload.width_root_scale = float(getattr(obj, "width_root_scale", 1.0))
        payload.width_tip_scale = float(getattr(obj, "width_tip_scale", 1.0))
        payload.casts_shadows = int(getattr(obj, "casts_shadows", True))
        payload.receives_shadows = int(getattr(obj, "receives_shadows", True))
        payload.visible = int(getattr(obj, "visible", True))
        return payload

    def _marshal_settings(self, settings):
        payload = _RenderSettings()
        payload.width = int(settings.width)
        payload.height = int(settings.height)
        payload.pixel_samples = int(settings.pixel_samples)
        payload.light_samples = int(settings.light_samples)
        payload.max_recursion = int(settings.max_recursion)
        payload.use_path_tracing = int(settings.use_path_tracing)
        payload.choose_one_light = int(settings.choose_one_light)
        payload.show_lights = int(settings.show_lights)
        payload.sms_enabled = int(settings.sms_enabled)
        payload.sms_max_iterations = int(settings.sms_max_iterations)
        payload.sms_threshold = float(settings.sms_threshold)
        payload.sms_max_chain_depth = int(settings.sms_max_chain_depth)
        payload.sms_biased = int(settings.sms_biased)
        payload.sms_bernoulli_trials = int(settings.sms_bernoulli_trials)
        payload.sms_multi_trials = int(settings.sms_multi_trials)
        payload.sms_photon_count = int(settings.sms_photon_count)
        payload.sms_max_photon_seeds = int(settings.sms_max_photon_seeds)
        payload.sms_two_stage = int(settings.sms_two_stage)
        payload.sms_use_levenberg_marquardt = int(settings.sms_use_levenberg_marquardt)
        payload.sms_seeding_mode = int(settings.sms_seeding_mode)
        payload.sms_target_bounces = int(settings.sms_target_bounces)
        payload.sms_extended = int(settings.sms_extended)
        payload.adaptive_max_samples = int(settings.adaptive_max_samples)
        payload.adaptive_threshold = float(settings.adaptive_threshold)
        payload.adaptive_show_map = int(settings.adaptive_show_map)
        payload.path_guiding_enabled = int(settings.path_guiding_enabled)
        payload.path_guiding_training_iterations = int(settings.path_guiding_training_iterations)
        payload.path_guiding_training_spp = int(settings.path_guiding_training_spp)
        payload.path_guiding_combine_training = int(settings.path_guiding_combine_training)
        payload.path_guiding_online = int(settings.path_guiding_online)
        payload.path_guiding_warmup_iterations = int(settings.path_guiding_warmup_iterations)
        payload.path_guiding_alpha = float(settings.path_guiding_alpha)
        payload.path_guiding_learned_alpha = int(settings.path_guiding_learned_alpha)
        payload.path_guiding_max_depth = int(settings.path_guiding_max_depth)
        payload.path_guiding_max_light_depth = int(settings.path_guiding_max_light_depth)
        payload.path_guiding_sampling_type = int(settings.path_guiding_sampling_type)
        payload.path_guiding_ris_candidates = int(settings.path_guiding_ris_candidates)
        payload.stability_direct_clamp = float(settings.stability_direct_clamp)
        payload.stability_indirect_clamp = float(settings.stability_indirect_clamp)
        payload.stability_filter_glossy = float(settings.stability_filter_glossy)
        payload.stability_rr_min_depth = int(settings.stability_rr_min_depth)
        payload.stability_rr_threshold = float(settings.stability_rr_threshold)
        payload.stability_max_diffuse_bounce = int(settings.stability_max_diffuse_bounce)
        payload.stability_max_glossy_bounce = int(settings.stability_max_glossy_bounce)
        payload.stability_max_transmission_bounce = int(settings.stability_max_transmission_bounce)
        payload.stability_max_translucent_bounce = int(settings.stability_max_translucent_bounce)
        payload.stability_max_volume_bounce = int(settings.stability_max_volume_bounce)
        payload.stability_use_light_bvh = int(settings.stability_use_light_bvh)
        payload.stability_optimal_mis = int(settings.stability_optimal_mis)
        payload.stability_optimal_mis_training_iterations = int(settings.stability_optimal_mis_training_iterations)
        payload.stability_optimal_mis_tile_size = int(settings.stability_optimal_mis_tile_size)
        payload.oidn_denoise = int(settings.oidn_denoise)
        payload.oidn_quality = int(settings.oidn_quality)
        payload.oidn_device = int(settings.oidn_device)
        payload.oidn_prefilter = int(settings.oidn_prefilter)
        payload.progressive_enabled = int(settings.progressive_enabled)
        payload.progressive_samples_per_pass = int(settings.progressive_samples_per_pass)
        payload.use_zsobol = int(settings.use_zsobol)
        payload.pixel_filter = int(settings.pixel_filter)
        payload.pixel_filter_width = float(settings.pixel_filter_width)
        payload.pixel_filter_param_a = float(settings.pixel_filter_param_a)
        payload.pixel_filter_param_b = float(settings.pixel_filter_param_b)
        payload.temporary_directory = self._cstring(settings.temporary_directory)
        # ABI v5 rasterizer-type selector + per-rasterizer config.
        payload.rasterizer_kind = int(getattr(settings, "rasterizer_kind", 0))
        payload.bidir_max_eye_depth = int(getattr(settings, "bidir_max_eye_depth", 0))
        payload.bidir_max_light_depth = int(getattr(settings, "bidir_max_light_depth", 0))
        payload.vcm_merge_radius = float(getattr(settings, "vcm_merge_radius", 0.0))
        payload.vcm_enable_vc = int(getattr(settings, "vcm_enable_vc", 0))
        payload.vcm_enable_vm = int(getattr(settings, "vcm_enable_vm", 0))
        payload.mlt_bootstrap = int(getattr(settings, "mlt_bootstrap", 0))
        payload.mlt_chains = int(getattr(settings, "mlt_chains", 0))
        payload.mlt_mutations_per_pixel = int(getattr(settings, "mlt_mutations_per_pixel", 0))
        payload.mlt_large_step_prob = float(getattr(settings, "mlt_large_step_prob", 0.0))
        payload.use_region = int(bool(getattr(settings, "use_region", False)))
        payload.region_left = int(getattr(settings, "region_left", 0))
        payload.region_top = int(getattr(settings, "region_top", 0))
        payload.region_right = int(getattr(settings, "region_right", 0))
        payload.region_bottom = int(getattr(settings, "region_bottom", 0))
        payload.film_transparent = int(bool(getattr(settings, "film_transparent", False)))
        payload.aov_mask = int(getattr(settings, "aov_mask", 0))
        return payload


def _decode_bridge_warnings(result) -> list[str]:
    """Split the ABI v9 `warnings` buffer into individual messages.

    The native side packs non-fatal diagnostics newline-separated into a
    fixed buffer (empty when there's nothing to report).  Kept a
    module-level function, not a closure, so the marshalling tests can
    exercise it against a hand-built `_RenderResult`."""

    raw = getattr(result, "warnings", b"")
    if not raw:
        return []
    text = raw.decode("utf-8", "replace") if isinstance(raw, bytes) else str(raw)
    return [line for line in (part.strip() for part in text.split("\n")) if line]


def render_scene(
    scene,
    settings,
    bridge_path: str | None = None,
    progress=None,
    image_update=None,
    progress_info=None,
) -> RenderImage:
    library = _load_library(bridge_path)
    handle = _SceneHandle(scene, settings)
    error_buffer = ctypes.create_string_buffer(2048)
    result = _RenderResult()

    progress_callback = None
    progress_pointer = None
    if progress is not None:
        def _bridge_progress(_user_data, progress_value, title):
            title_text = title.decode("utf-8", errors="replace") if title else ""
            return 1 if progress(float(progress_value), title_text) else 0

        progress_callback = _PROGRESS_CALLBACK(_bridge_progress)
        progress_pointer = ctypes.cast(progress_callback, ctypes.c_void_p)

    progress_info_callback = None
    progress_info_pointer = None
    if progress_info is not None:
        def _bridge_progress_info(_user_data, info_ptr):
            if not info_ptr:
                return 1
            info = info_ptr.contents
            title_text = info.title.decode("utf-8", errors="replace") if info.title else ""
            return 1 if progress_info(
                float(info.progress),
                float(info.elapsed_seconds),
                float(info.remaining_seconds),
                bool(info.has_remaining),
                title_text,
            ) else 0

        progress_info_callback = _PROGRESS_INFO_CALLBACK(_bridge_progress_info)
        progress_info_pointer = ctypes.cast(progress_info_callback, ctypes.c_void_p)

    image_callback = None
    image_pointer = None
    if image_update is not None:
        def _bridge_image(_user_data, rgba16, region_width, region_height, full_width, full_height, rc_top, rc_left):
            value_count = int(region_width) * int(region_height) * 4
            rgba16_bytes = ctypes.string_at(rgba16, value_count * ctypes.sizeof(ctypes.c_uint16))
            return 1 if image_update(
                rgba16_bytes,
                int(region_width),
                int(region_height),
                int(full_width),
                int(full_height),
                int(rc_top),
                int(rc_left),
            ) else 0

        image_callback = _IMAGE_CALLBACK(_bridge_image)
        image_pointer = ctypes.cast(image_callback, ctypes.c_void_p)

    if progress_info_pointer is not None:
        success = library.rise_blender_render_scene_ex(
            ctypes.byref(handle.scene),
            ctypes.byref(handle.settings),
            progress_pointer,
            progress_info_pointer,
            image_pointer,
            None,
            ctypes.byref(result),
            error_buffer,
            len(error_buffer),
        )
    else:
        success = library.rise_blender_render_scene(
            ctypes.byref(handle.scene),
            ctypes.byref(handle.settings),
            progress_pointer,
            image_pointer,
            None,
            ctypes.byref(result),
            error_buffer,
            len(error_buffer),
        )

    if not success:
        message = _decode_error(error_buffer) or "The RISE bridge failed to render the scene."
        raise BridgeError(message)

    try:
        warnings = _decode_bridge_warnings(result)

        value_count = int(result.width) * int(result.height) * 4
        if value_count == 0:
            return RenderImage(width=0, height=0, rgba=[], warnings=warnings)

        array_type = ctypes.c_float * value_count
        rgba = list(ctypes.cast(result.rgba, ctypes.POINTER(array_type)).contents)
        pixel_count = int(result.width) * int(result.height)
        aov_depth = None
        if result.aov_depth and pixel_count > 0:
            aov_depth = list(ctypes.cast(result.aov_depth, ctypes.POINTER(ctypes.c_float * pixel_count)).contents)
        aov_normal = None
        if result.aov_normal and pixel_count > 0:
            aov_normal = list(ctypes.cast(result.aov_normal, ctypes.POINTER(ctypes.c_float * (pixel_count * 3))).contents)
        aov_albedo = None
        if result.aov_albedo and pixel_count > 0:
            aov_albedo = list(ctypes.cast(result.aov_albedo, ctypes.POINTER(ctypes.c_float * (pixel_count * 3))).contents)
        return RenderImage(
            width=int(result.width), height=int(result.height), rgba=rgba,
            is_auto=bool(result.is_auto),
            resolved_integrator=result.resolved_integrator.decode("utf-8", "replace"),
            resolve_reason=result.resolve_reason.decode("utf-8", "replace"),
            warnings=warnings,
            aov_depth=aov_depth,
            aov_normal=aov_normal,
            aov_albedo=aov_albedo,
        )
    finally:
        library.rise_blender_free_render_result(ctypes.byref(result))


def export_scene(scene, settings, scene_path: str, bridge_path: str | None = None) -> list[str]:
    """Write the scene as a native .RISEscene (ABI v28); returns the
    bridge's warnings about what the scene language could not carry.

    The bridge builds the job exactly as a render would and records the
    scene-language chunk for everything it registers, so the file is the
    render's own translation.  Waits for the engine while a render holds
    it (the export is not refused as busy); raises BridgeError on failure.
    """
    library = _load_library(bridge_path)
    handle = _SceneHandle(scene, settings)
    error_buffer = ctypes.create_string_buffer(4096)
    warnings_buffer = ctypes.create_string_buffer(65536)
    ok = library.rise_blender_export_scene(
        ctypes.byref(handle.scene),
        ctypes.byref(handle.settings),
        os.fsencode(os.path.abspath(scene_path)),
        warnings_buffer,
        len(warnings_buffer),
        error_buffer,
        len(error_buffer),
    )
    if not ok:
        # The export waits for the engine (it is never refused as busy).
        raise BridgeError(_decode_error(error_buffer) or "RISE scene export failed.")
    text = warnings_buffer.value.decode("utf-8", errors="replace")
    return [line for line in (part.strip() for part in text.split("\n")) if line]


class ViewportSession:
    """Persistent native RISE viewport session (ABI v27/v28).

    Builds the RISE scene and TLAS once via ``rise_blender_viewport_create``
    and renders arbitrary viewport camera poses via ``render()`` without
    re-exporting meshes or materials.  ``set_object_transforms`` (ABI v28)
    moves objects in place.

    Thread contract: one thread at a time may call ``render`` /
    ``set_object_transforms`` (the viewport worker), while ``close`` may be
    called from any thread at any time.  A ``close`` that lands while a
    native call is in flight is deferred to the end of that call, so the
    native session pointer is never destroyed under a running call (the
    native destroy only defers on the ENGINE lock, which a call that has
    passed the Python-side check but not yet taken that lock does not hold).
    """

    def __init__(self, scene_data, render_settings, bridge_path: str | None = None, prepared: dict | None = None):
        self._library = _load_library(bridge_path)
        self._session = None
        self._lock = threading.Lock()
        self._in_call = False
        self._close_pending = False
        # `prepared` (optional) caches the marshalled scene across retries of
        # a build that found the engine busy, so a busy retry does not
        # marshal the scene again.
        handle = prepared.get("handle") if prepared is not None else None
        if handle is None:
            handle = _SceneHandle(scene_data, render_settings)
            if prepared is not None:
                prepared["handle"] = handle
        error_buffer = ctypes.create_string_buffer(2048)
        session = self._library.rise_blender_viewport_create(
            ctypes.byref(handle.scene),
            ctypes.byref(handle.settings),
            error_buffer,
            len(error_buffer),
        )
        if not session:
            message = _decode_error(error_buffer) or "Failed to create RISE viewport session."
            if "engine busy" in message.lower():
                raise BridgeBusyError(message)
            raise BridgeError(message)
        self._session = session

    @property
    def closed(self) -> bool:
        return self._session is None or self._close_pending

    def _begin_call(self):
        with self._lock:
            if not self._session or self._close_pending:
                raise BridgeError("RISE viewport session has been closed.")
            if self._in_call:
                raise BridgeError("RISE viewport session is already in use by another thread.")
            self._in_call = True
            return self._session

    def _end_call(self):
        destroy = None
        with self._lock:
            self._in_call = False
            if self._close_pending:
                destroy, self._session = self._session, None
                self._close_pending = False
        if destroy:
            self._library.rise_blender_viewport_destroy(destroy)

    def render(self, camera_data, *, use_polish: bool = False) -> RenderImage:
        session = self._begin_call()
        try:
            camera = _SceneHandle._marshal_camera(None, camera_data)
            result = _RenderResult()
            error_buffer = ctypes.create_string_buffer(2048)
            ok = self._library.rise_blender_viewport_render(
                session,
                ctypes.byref(camera),
                1 if use_polish else 0,
                ctypes.byref(result),
                error_buffer,
                len(error_buffer),
            )
            if not ok:
                message = _decode_error(error_buffer) or "RISE viewport render failed."
                if "engine busy" in message.lower():
                    raise BridgeBusyError(message)
                raise BridgeError(message)
            try:
                warnings = _decode_bridge_warnings(result)
                value_count = int(result.width) * int(result.height) * 4
                if value_count == 0 or not result.rgba:
                    return RenderImage(width=0, height=0, rgba=[], warnings=warnings)
                # A ctypes float array, not a list: it supports the buffer
                # protocol, so gpu.types.Buffer takes it with one memcpy
                # instead of a Python float object per channel.
                rgba = (ctypes.c_float * value_count)()
                ctypes.memmove(rgba, result.rgba, value_count * ctypes.sizeof(ctypes.c_float))
                return RenderImage(
                    width=int(result.width),
                    height=int(result.height),
                    rgba=rgba,
                    warnings=warnings,
                )
            finally:
                self._library.rise_blender_free_render_result(ctypes.byref(result))
        finally:
            self._end_call()

    def set_object_transforms(self, transforms) -> None:
        """Move objects in place; ``transforms`` maps RISE object name -> 16 floats (row-major)."""
        items = list(transforms.items()) if hasattr(transforms, "items") else list(transforms)
        if not items:
            return
        session = self._begin_call()
        try:
            count = len(items)
            names = (ctypes.c_char_p * count)(*[str(name).encode("utf-8") for name, _ in items])
            flat = []
            for name, matrix in items:
                values = [float(v) for v in matrix]
                if len(values) != 16:
                    raise BridgeError(f"Viewport transform for '{name}' has {len(values)} values, expected 16.")
                flat.extend(values)
            matrices = (ctypes.c_float * len(flat))(*flat)
            error_buffer = ctypes.create_string_buffer(2048)
            ok = self._library.rise_blender_viewport_set_object_transforms(
                session, names, matrices, count, error_buffer, len(error_buffer)
            )
            if not ok:
                message = _decode_error(error_buffer) or "RISE viewport transform update failed."
                if "engine busy" in message.lower():
                    raise BridgeBusyError(message)
                raise BridgeError(message)
        finally:
            self._end_call()

    def close(self):
        destroy = None
        with self._lock:
            if self._in_call:
                self._close_pending = True
                return
            destroy, self._session = self._session, None
        if destroy and self._library is not None:
            self._library.rise_blender_viewport_destroy(destroy)

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass


def shutdown():
    if _LOADED_LIBRARY is not None:
        _LOADED_LIBRARY.rise_blender_shutdown()
