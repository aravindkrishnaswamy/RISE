import bpy

from . import bridge, material_bake
from .engine import RISEBlenderRenderEngine, get_last_auto_resolution
from .properties import addon_preferences


def _preferences_and_capabilities(context):
    preferences = addon_preferences(context)
    if not preferences:
        return None, None, "Add-on preferences are unavailable."

    try:
        capabilities = bridge.get_capabilities(preferences.bridge_library_path)
        return preferences, capabilities, None
    except bridge.BridgeError as exc:
        return preferences, None, str(exc)


class _RISEPanel(bpy.types.Panel):
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "render"
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        return context.engine in cls.COMPAT_ENGINES


class RISE_RENDER_PT_settings(_RISEPanel):
    bl_label = "RISE Settings"

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        settings = context.scene.rise
        layout.prop(settings, "rasterizer_type")

        # Phase 7b — when Auto is selected, surface what the dispatcher
        # resolved to on the most recent render (set by engine.py).  The
        # dispatcher uses canonical per-integrator defaults, so the BDPT /
        # VCM / MLT knobs below are intentionally NOT shown for Auto.
        if settings.rasterizer_type in ("9", "10"):
            res = get_last_auto_resolution()
            box = layout.box()
            if res.get("is_auto") and res.get("integrator"):
                box.label(text="Auto \u2192 " + res["integrator"].upper(), icon="CHECKMARK")
                if res.get("reason"):
                    box.label(text=res["reason"], icon="INFO")
            else:
                box.label(text="Auto - render to resolve the integrator", icon="INFO")
        layout.prop(settings, "pixel_samples")
        layout.prop(settings, "light_samples")
        layout.prop(settings, "max_recursion")
        layout.prop(settings, "use_world_ambient")
        layout.prop(settings, "choose_one_light")
        layout.prop(settings, "show_lights")
        layout.prop(settings, "use_zsobol")
        layout.prop(settings, "skip_collections_pattern")

        rk = settings.rasterizer_type
        # BDPT / VCM / MLT subpath knobs — collapsible "Advanced"
        # row that only shows for the integrators that consume them.
        if rk in ("3", "4", "5", "6", "7", "8"):
            sub = layout.box()
            sub.label(text="Bidirectional / MLT", icon="LIGHT_DATA")
            sub.prop(settings, "bidir_max_eye_depth")
            sub.prop(settings, "bidir_max_light_depth")
        if rk in ("5", "6"):
            sub = layout.box()
            sub.label(text="VCM", icon="OUTLINER_OB_LIGHTPROBE")
            sub.prop(settings, "vcm_merge_radius")
            sub.prop(settings, "vcm_enable_vc")
            sub.prop(settings, "vcm_enable_vm")
        if rk in ("7", "8"):
            sub = layout.box()
            sub.label(text="MLT", icon="GROUP_VERTEX")
            sub.prop(settings, "mlt_bootstrap")
            sub.prop(settings, "mlt_chains")
            sub.prop(settings, "mlt_mutations_per_pixel")
            sub.prop(settings, "mlt_large_step_prob")


def sms_panel_enabled(rasterizer_type) -> bool:
    """Return True when the active rasterizer consumes SMS settings.

    Only Path Tracing (Pel = "1", Spectral = "2") passes ``sms_config`` to
    RISE; BDPT, VCM, MLT, Auto, and legacy Pixel Rasterizer do not.
    """
    return str(rasterizer_type) in ("1", "2")


class RISE_RENDER_PT_path_tracing(_RISEPanel):
    bl_label = "Path Tracing"
    bl_options = {"DEFAULT_CLOSED"}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        settings = context.scene.rise
        enabled = sms_panel_enabled(settings.rasterizer_type)
        if not enabled:
            layout.label(
                text="SMS applies to Path Tracing (Pel / Spectral) only.",
                icon="INFO",
            )

        sms_root = layout.column()
        sms_root.enabled = enabled
        sms_root.prop(settings, "sms_enabled")

        sms_col = sms_root.column()
        sms_col.enabled = settings.sms_enabled
        sms_col.prop(settings, "sms_seeding_mode")
        sms_col.prop(settings, "sms_target_bounces")
        sms_col.prop(settings, "sms_extended")
        sms_col.prop(settings, "sms_max_iterations")
        sms_col.prop(settings, "sms_threshold")
        sms_col.prop(settings, "sms_max_chain_depth")
        sms_col.prop(settings, "sms_biased")
        sms_col.prop(settings, "sms_bernoulli_trials")
        sms_col.prop(settings, "sms_multi_trials")
        sms_col.prop(settings, "sms_two_stage")
        sms_col.prop(settings, "sms_use_levenberg_marquardt")
        sms_col.prop(settings, "sms_photon_count")
        sms_col.prop(settings, "sms_max_photon_seeds")


class RISE_RENDER_PT_adaptive(_RISEPanel):
    bl_label = "Adaptive Sampling"
    bl_options = {"DEFAULT_CLOSED"}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        settings = context.scene.rise
        layout.prop(settings, "adaptive_max_samples")

        detail_col = layout.column()
        detail_col.enabled = settings.adaptive_max_samples > 0
        detail_col.prop(settings, "adaptive_threshold")
        detail_col.prop(settings, "adaptive_show_map")


class RISE_RENDER_PT_guiding(_RISEPanel):
    bl_label = "Path Guiding"
    bl_options = {"DEFAULT_CLOSED"}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        settings = context.scene.rise
        _preferences, capabilities, error_message = _preferences_and_capabilities(context)
        supports_guiding = capabilities is not None and capabilities.supports_path_guiding

        if error_message and capabilities is None:
            layout.label(text=error_message, icon="ERROR")

        toggle_row = layout.row()
        toggle_row.enabled = supports_guiding
        toggle_row.prop(settings, "path_guiding_enabled")

        if capabilities is not None and not capabilities.supports_path_guiding:
            layout.label(text="This bridge build does not include OpenPGL.", icon="INFO")

        guiding_col = layout.column()
        guiding_col.enabled = supports_guiding and settings.path_guiding_enabled
        guiding_col.prop(settings, "path_guiding_training_iterations")
        guiding_col.prop(settings, "path_guiding_training_spp")
        guiding_col.prop(settings, "path_guiding_combine_training")
        guiding_col.prop(settings, "path_guiding_online")
        guiding_col.prop(settings, "path_guiding_warmup_iterations")
        guiding_col.prop(settings, "path_guiding_alpha")
        guiding_col.prop(settings, "path_guiding_learned_alpha")
        guiding_col.prop(settings, "path_guiding_max_depth")
        guiding_col.prop(settings, "path_guiding_max_light_depth")
        guiding_col.prop(settings, "path_guiding_sampling_type")
        guiding_col.prop(settings, "path_guiding_ris_candidates")


class RISE_RENDER_PT_stability(_RISEPanel):
    bl_label = "Stability"
    bl_options = {"DEFAULT_CLOSED"}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        settings = context.scene.rise
        layout.prop(settings, "stability_direct_clamp")
        layout.prop(settings, "stability_indirect_clamp")
        layout.prop(settings, "stability_filter_glossy")
        layout.prop(settings, "stability_rr_min_depth")
        layout.prop(settings, "stability_rr_threshold")
        layout.prop(settings, "stability_max_diffuse_bounce")
        layout.prop(settings, "stability_max_glossy_bounce")
        layout.prop(settings, "stability_max_transmission_bounce")
        layout.prop(settings, "stability_max_translucent_bounce")
        layout.prop(settings, "stability_max_volume_bounce")
        layout.prop(settings, "stability_use_light_bvh")
        layout.prop(settings, "stability_optimal_mis")
        omis_col = layout.column()
        omis_col.enabled = settings.stability_optimal_mis
        omis_col.prop(settings, "stability_optimal_mis_training_iterations")
        omis_col.prop(settings, "stability_optimal_mis_tile_size")


class RISE_RENDER_PT_output(_RISEPanel):
    bl_label = "Output"
    bl_options = {"DEFAULT_CLOSED"}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        settings = context.scene.rise
        _preferences, capabilities, error_message = _preferences_and_capabilities(context)
        supports_oidn = capabilities is not None and capabilities.supports_oidn

        if error_message and capabilities is None:
            layout.label(text=error_message, icon="ERROR")

        oidn_row = layout.row()
        oidn_row.enabled = supports_oidn
        oidn_row.prop(settings, "oidn_denoise")

        oidn_col = layout.column()
        oidn_col.enabled = supports_oidn and settings.oidn_denoise
        oidn_col.prop(settings, "oidn_quality")
        oidn_col.prop(settings, "oidn_device")
        oidn_col.prop(settings, "oidn_prefilter")

        if capabilities is not None and not capabilities.supports_oidn:
            layout.label(text="This bridge build does not include OIDN.", icon="INFO")

        layout.separator()
        layout.prop(settings, "progressive_enabled")
        prog_col = layout.column()
        prog_col.enabled = settings.progressive_enabled
        prog_col.prop(settings, "progressive_samples_per_pass")

        layout.separator()
        layout.prop(settings, "pixel_filter")
        filter_col = layout.column()
        filter_col.enabled = settings.pixel_filter != "0"
        filter_col.prop(settings, "pixel_filter_width")
        filter_col.prop(settings, "pixel_filter_param_a")
        filter_col.prop(settings, "pixel_filter_param_b")

        layout.separator()
        layout.operator("rise.export_risescene", icon="EXPORT")


class RISE_RENDER_PT_bridge(_RISEPanel):
    bl_label = "Bridge"
    bl_options = {"DEFAULT_CLOSED"}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        preferences = addon_preferences(context)
        if not preferences:
            layout.label(text="Add-on preferences are unavailable.", icon="ERROR")
            return

        layout.prop(preferences, "bridge_library_path")

        resolved_path, error_message = bridge.bridge_status(preferences.bridge_library_path)
        if error_message:
            layout.label(text=error_message, icon="ERROR")
            return

        layout.label(text=resolved_path, icon="CHECKMARK")

        try:
            capabilities = bridge.get_capabilities(preferences.bridge_library_path)
        except bridge.BridgeError as exc:
            layout.label(text=str(exc), icon="ERROR")
            return

        layout.label(text=f"ABI Version: {capabilities.api_version}", icon="INFO")
        layout.label(
            text=f"OIDN: {'Enabled' if capabilities.supports_oidn else 'Unavailable'}",
            icon="CHECKMARK" if capabilities.supports_oidn else "INFO",
        )
        layout.label(
            text=f"Path Guiding: {'Enabled' if capabilities.supports_path_guiding else 'Unavailable'}",
            icon="CHECKMARK" if capabilities.supports_path_guiding else "INFO",
        )
        layout.label(
            text=f"VDB Volumes: {'Enabled' if capabilities.supports_vdb_volumes else 'Unavailable'}",
            icon="CHECKMARK" if capabilities.supports_vdb_volumes else "INFO",
        )


def _job_running(job_type: str) -> bool:
    """``bpy.app.is_job_running``, tolerant of a Blender without it or one
    that no longer knows ``job_type`` (it raises TypeError for an unknown
    name): an unknown job type is not running."""
    is_job_running = getattr(bpy.app, "is_job_running", None)
    if is_job_running is None:
        return False
    try:
        return bool(is_job_running(job_type))
    except (TypeError, ValueError):
        return False


class RISE_OT_bake_materials(bpy.types.Operator):
    """Explicit manual DIFFUSE COLOR / Roughness / Normal approximation.

    Visits complex materials and materials with active procedural texture
    nodes (e.g. Voronoi, Noise, White Noise, Checker) on scene MESH objects
    once using the first encountered object, temporarily switches to Cycles,
    saves successful channels, and restores the engine. Existing diffuse
    selects a synthetic dielectric (metallic0), with optional roughness/normal,
    on later exports. Other lobes are not preserved. Failed channels can
    retain prior cache. Default retries regardless of metadata; optional skip
    uses any existing channel file, even stale. Simple materials (including
    natively translated Voronoi/Noise/White Noise) also render directly
    without baking. Tangent has its separate automatic corner producer.
    Retry explicitly after shader changes: the limited fingerprint does not
    detect every edit. See docs/BLENDER_MATERIAL_TRANSLATION.md.
    """

    bl_idname = "rise.bake_materials"
    bl_label = "Bake Procedural Materials for RISE"
    bl_description = (
        "Manually approximate complex or procedural-texture materials with "
        "Diffuse COLOR, Roughness and Normal PNGs. Existing diffuse enables a "
        "dielectric cache; other lobes are dropped. Retry after edits; not "
        "every edit is detected."
    )
    bl_options = {"REGISTER"}

    bake_resolution: bpy.props.IntProperty(
        name="Bake Resolution",
        description="Square texture resolution (per channel) of the baked PNGs",
        default=1024,
        min=128,
        max=8192,
    )
    only_unbaked: bpy.props.BoolProperty(
        name="Skip Already-Baked Materials",
        description=(
            "Skip materials with any existing recorded channel file, even stale "
            "or without diffuse. A missing diffuse-path file alone does not "
            "skip. Disable to retry regardless of cache."
        ),
        default=False,
    )

    @classmethod
    def poll(cls, context):
        return context.scene is not None

    def execute(self, context):
        scene = context.scene
        prev_engine = scene.render.engine
        switch = prev_engine != "CYCLES"
        # The bake runs through the scene's own Render (RE_NewSceneRender),
        # which a running render, bake or compositor job is using: an exec
        # bake from Python skips Blender's job queue and would drive -- and
        # free -- that job's engine.
        for job_type, what in (("RENDER", "render"), ("OBJECT_BAKE", "bake"), ("COMPOSITE", "compositor job")):
            if _job_running(job_type):
                self.report({"ERROR"}, f"RISE bake: wait for the running {what} to finish.")
                return {"CANCELLED"}
        # Switching the engine kills and JOINS running preview jobs while this
        # operator holds the Python GIL; a RISE preview's render() needs the
        # GIL to finish, so that would hang Blender (as for the export).
        if switch and _job_running("RENDER_PREVIEW"):
            self.report({"ERROR"}, "RISE bake: wait for the material previews to finish rendering.")
            return {"CANCELLED"}
        if switch:
            scene.render.engine = "CYCLES"
        try:
            count = material_bake.bake_complex_materials_in_scene(
                scene,
                resolution=int(self.bake_resolution),
                only_unbaked=bool(self.only_unbaked),
                report=lambda msg: self.report({"INFO"}, msg),
            )
        finally:
            if switch:
                scene.render.engine = prev_engine

        if count == 0:
            self.report(
                {"INFO"},
                "RISE: No new channel images saved (no eligible materials, skipped, or failed)",
            )
        else:
            self.report({"INFO"}, f"RISE: Saved channel images for {count} material(s)")
        return {"FINISHED"}


class RISE_OT_clear_baked_materials(bpy.types.Operator):
    """Clear the seven defined keys for the selected material subset.
    Selection uses any existing channel file OR a diffuse-path property;
    attempt-only failures and arbitrary rise_baked_* keys are not removed.

    Viable complex materials with a cleared attempted marker require a
    manual bake before render; no automatic bake or PNG deletion occurs.
    Failed attempt-only materials may not pass the selection check below;
    the default Bake button can retry them regardless of attempted hash.
    """

    bl_idname = "rise.clear_baked_materials"
    bl_label = "Clear RISE Bake Cache"
    bl_description = (
        "Remove the seven defined bake metadata keys from materials with an "
        "existing channel file or diffuse-path property. Attempt-only failures "
        "and other custom keys remain; PNG files are not deleted."
    )
    bl_options = {"REGISTER"}

    def execute(self, context):
        count = 0
        for mat in bpy.data.materials:
            if material_bake.baked_paths(mat) is not None or material_bake.BAKED_DIFFUSE_KEY in mat:
                material_bake.clear_baked_metadata(mat)
                count += 1
        self.report({"INFO"}, f"RISE: Cleared bake cache on {count} material(s)")
        return {"FINISHED"}


class RISE_RENDER_PT_materials(_RISEPanel):
    """Render-properties panel: the Bake button + cache diagnostics.

    Workflow (see docs/BLENDER_MATERIAL_TRANSLATION.md manual channel bake):

      1. User authors a Cycles material with a complex node graph
         (Mix Shader or AO on an ordinary input other than Tangent).
      2. User clicks **Bake Procedural Materials** once.  RISE swaps
         to Cycles, bakes Diffuse / Roughness / Normal to PNGs under
         ``<tmp>/rise_baked/<material>_*.png``, stores the paths as
         ID properties, and swaps back.
      3. User clicks Render. Existing diffuse selects the synthetic dielectric
         approximation; roughness/normal are optional and other lobes dropped.
      4. A detected fingerprint edit changes the attempted comparison; the next
         Render asks for another manual attempt if a viable proxy exists.
         A stored successful cache may also show a stale UI warning. Matching
         attempted hashes allow render after failures or missing PNGs.
         Not every shader edit changes the limited fingerprint.
         Tangent-only graphs have their own isolated export-time producer.

    This panel is the place users come to (a) trigger the bake and
    (b) confirm what's in the cache.
    """

    bl_label = "RISE Material Baking"

    def draw(self, context):
        layout = self.layout

        # `needs_bake_attempt` is the single source of truth that
        # `engine.render()`'s gate also uses — panel CTA and render
        # gate stay aligned.
        scene = context.scene
        needs_bake = [
            mat.name
            for mat in material_bake.materials_needing_bake(scene)
        ]
        already_baked: list[tuple[str, str, bool]] = []
        for mat in bpy.data.materials:
            paths = material_bake.baked_paths(mat)
            if paths is not None:
                channels = ", ".join(sorted(paths.keys()))
                stale = material_bake.baked_cache_is_stale(mat)
                already_baked.append((mat.name, channels, stale))

        if needs_bake:
            box = layout.box()
            names = ", ".join(needs_bake[:3])
            if len(needs_bake) > 3:
                names += f", … +{len(needs_bake) - 3} more"
            box.label(
                text=f"{len(needs_bake)} material(s) need baking: {names}",
                icon="ERROR",
            )
            box.label(
                text="Click Bake below before rendering — render will abort otherwise.",
                icon="BLANK1",
            )

        # Primary CTA — make the Bake button big and obvious.
        col = layout.column(align=True)
        col.scale_y = 1.6
        col.operator(
            "rise.bake_materials",
            text="Bake Procedural Materials",
            icon="RENDER_STILL",
        )

        layout.separator()
        layout.label(
            text=(
                "RISE renders simple materials (Image Texture, Voronoi/Noise/"
                "White Noise, Mapping, single Principled BSDF) directly."
            ),
            icon="INFO",
        )
        layout.label(
            text=(
                "Manual complex-material bakes approximate three channels; "
                "existing diffuse enables the dielectric cache."
            ),
            icon="BLANK1",
        )
        layout.label(
            text="Retry after shader edits; the hash does not detect every change.",
            icon="BLANK1",
        )

        # Diagnostic: cache state — useful for confirming a bake
        # landed and for spotting stale-cache materials before render.
        box = layout.box()
        box.label(text="Bake cache:", icon="MATERIAL")
        if not already_baked:
            box.label(text="  (no baked materials yet)")
        else:
            for name, channels, stale in already_baked:
                stale_tag = " — STALE, retry manually (not a render gate)" if stale else ""
                box.label(text=f"  {name}: {channels}{stale_tag}")

        layout.operator("rise.clear_baked_materials", icon="X")


class RISE_CAMERA_PT_photographic(bpy.types.Panel):
    """Properties → Camera tab: RISE-specific photographic settings.

    Surfaces ISO (Cycles-incompatible) on the active camera so users
    can drive RISE's EV-compensation pipeline without leaving the
    camera-data panel.  Focal length, sensor size, f-stop, focus
    distance, aperture blades / rotation / ratio, and lens shift are
    all read directly from Blender's stock camera-data fields — the
    existing Cycles UI panels remain the authoring surface for them.
    """

    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "data"
    bl_label = "RISE Photographic"
    bl_options = {"DEFAULT_CLOSED"}
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        if context.engine not in cls.COMPAT_ENGINES:
            return False
        if context.camera is None:
            return False
        return True

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        camera_data = context.camera
        rise_settings = getattr(camera_data, "rise_camera", None)
        if rise_settings is None:
            layout.label(text="rise_camera property not registered", icon="ERROR")
            return

        layout.label(
            text=(
                "ISO drives RISE's EV-compensation pipeline.  "
                "Other photographic settings are read from the "
                "standard Camera and DOF panels."
            ),
            icon="INFO",
        )
        layout.prop(rise_settings, "iso")

        # Surface a read-only hint about which photographic params
        # are currently wired up (helps users spot when ISO is set
        # but f-stop is at default zero, which disables EV).
        dof = getattr(camera_data, "dof", None)
        info = layout.box()
        info.label(text="Current photographic state:", icon="CAMERA_DATA")
        info.label(text=f"Focal length: {getattr(camera_data, 'lens', 50.0):.2f} mm")
        info.label(text=f"Sensor: {getattr(camera_data, 'sensor_width', 36.0):.1f} × {getattr(camera_data, 'sensor_height', 24.0):.1f} mm  ({getattr(camera_data, 'sensor_fit', 'AUTO')})")
        if dof is not None:
            info.label(text=f"DOF enabled: {bool(getattr(dof, 'use_dof', False))}")
            info.label(text=f"f-stop: {getattr(dof, 'aperture_fstop', 0.0):.2f}")
            info.label(text=f"Focus distance: {getattr(dof, 'focus_distance', 0.0):.3f} m")
        else:
            info.label(text="DOF: (no dof sub-struct)")


class RISE_OT_export_risescene(bpy.types.Operator):
    """Export the active Blender scene to a native v7 .RISEscene file."""

    bl_idname = "rise.export_risescene"
    bl_label = "Export .RISEscene"
    bl_description = "Export the evaluated Blender scene to a native RISE ASCII SCENE 7 file"
    bl_options = {"REGISTER"}

    filepath: bpy.props.StringProperty(
        name="File Path",
        subtype="FILE_PATH",
        default="scene.RISEscene",
    )
    filter_glob: bpy.props.StringProperty(
        default="*.RISEscene",
        options={"HIDDEN"},
    )

    def invoke(self, context, _event):
        if not self.filepath or not self.filepath.lower().endswith(".risescene"):
            self.filepath = "scene.RISEscene"
        context.window_manager.fileselect_add(self)
        return {"RUNNING_MODAL"}

    def execute(self, context):
        import os
        from . import engine as engine_module

        resolved = bpy.path.abspath(self.filepath) if hasattr(bpy, "path") else self.filepath
        if not resolved or os.path.isdir(resolved):
            self.report({"ERROR"}, "RISE export requires a valid destination file path.")
            return {"CANCELLED"}
        if not resolved.lower().endswith(".risescene"):
            resolved += ".RISEscene"

        # Export through a render pass: Blender only builds a RENDER-mode
        # depsgraph (render modifier levels and visibility) for an engine's
        # render(), and the file must match what F12 renders.  Compositing
        # and the sequencer are switched off for the pass, since nothing is
        # rendered for them to process.
        if _job_running("RENDER"):
            # The running render's next view-layer pass could take the
            # armed export (Blender reuses the scene's Render for exec).
            self.report({"ERROR"}, "RISE export: wait for the running render to finish.")
            return {"CANCELLED"}
        if _job_running("OBJECT_BAKE"):
            # A bake renders through the SAME scene Render (RE_NewSceneRender):
            # the exec pass would drive -- and then free -- the bake's engine.
            self.report({"ERROR"}, "RISE export: wait for the running bake to finish.")
            return {"CANCELLED"}
        if _job_running("COMPOSITE"):
            # The compositor job reads the scene Render's size and then writes
            # into its result without a lock: the export pass replacing that
            # result (at a new size) would take the composite -- or be over-read.
            self.report({"ERROR"}, "RISE export: wait for the running compositor job to finish.")
            return {"CANCELLED"}

        scene = context.scene
        render = scene.render
        view_layer = context.view_layer
        # Under `blender -b` (no window) the context's view layer can be one
        # with "Use for Rendering" OFF, which `blender -b -f` would not render:
        # export the first enabled layer instead, as that render would.
        if getattr(bpy.app, "background", False) and not view_layer.use:
            view_layer = next((layer for layer in scene.view_layers if layer.use), view_layer)
        # Only settings that differ are written (and restored): assigning
        # render.engine runs ED_render_engine_changed even when unchanged,
        # which ends every Rendered viewport and rebuilds depsgraphs.
        changes = {}
        # Freestyle too: with it on, Blender computes a view map and renders a
        # stroke scene in the pass, for nothing.
        for attr, value in (("engine", RISEBlenderRenderEngine.bl_idname),
                            ("use_compositing", False), ("use_sequencer", False),
                            ("use_freestyle", False)):
            if getattr(render, attr) != value:
                changes[attr] = getattr(render, attr)
        # Switching the engine runs ED_render_engine_changed, which kills
        # and JOINS running preview jobs while this operator holds the
        # Python GIL -- a (Python) preview render needs the GIL to finish,
        # so that could hang Blender.  Ask for the previews to finish first.
        if "engine" in changes and _job_running("RENDER_PREVIEW"):
            self.report({"ERROR"}, "RISE export: wait for the material previews to finish rendering.")
            return {"CANCELLED"}
        # The pass writes an empty image into the active Render Result slot;
        # run it in a slot of its own so the user's last render survives.
        # RenderSlots has no remove(), so the "RISE export" slot is created
        # once and reused by every later export.
        render_image = next((image for image in bpy.data.images
                             if getattr(image, "type", None) == "RENDER_RESULT"), None)
        slots = getattr(render_image, "render_slots", None) if render_image is not None else None
        saved_slot = slots.active_index if slots is not None and len(slots) else None
        export_slot_index = None
        # ...and when no layer is enabled at all, enable the chosen one for
        # the pass so the armed export actually gets one (under -b Blender
        # renders only enabled layers, ignoring layer=).
        enabled_layer = bool(getattr(bpy.app, "background", False)) and not view_layer.use
        # Under -b every OTHER enabled layer would still get a pass -- a full
        # RENDER-mode depsgraph evaluation (render-level modifiers, Geometry
        # Nodes, particles) before claim() skips it: switch them off for the
        # pass too, and back on after.
        silenced_layers = [layer for layer in scene.view_layers
                           if getattr(bpy.app, "background", False) and layer.use and layer != view_layer]
        pending = engine_module.request_scene_export(resolved, view_layer.name)
        try:
            for attr in changes:
                setattr(render, attr, {"engine": RISEBlenderRenderEngine.bl_idname}.get(attr, False))
            if enabled_layer:
                view_layer.use = True
            for layer in silenced_layers:
                layer.use = False
            if saved_slot is not None:
                export_slot_index = _export_render_slot(slots, saved_slot)
                slots.active_index = export_slot_index
            # One pass, for the chosen view layer: `layer=` limits a GUI render
            # to it, and under `blender -b` (which ignores `layer=`) the other
            # layers were switched off above.  The armed export runs in this
            # layer's pass; engine._PendingSceneExport.claim makes any other
            # pass that still arrives return without rendering.  The scene is
            # the context scene (the operator's default).
            bpy.ops.render.render(layer=view_layer.name)
        except Exception as exc:
            self.report({"ERROR"}, f"RISE export failed: {exc}")
            return {"CANCELLED"}
        finally:
            engine_module.cancel_scene_export()
            if enabled_layer:
                try:
                    view_layer.use = False
                except Exception:
                    pass
            for layer in silenced_layers:
                try:
                    layer.use = True
                except Exception:
                    pass
            for attr, value in changes.items():
                try:
                    setattr(render, attr, value)
                except Exception:
                    pass
            if export_slot_index is not None:
                try:
                    slots.active_index = saved_slot
                except Exception:
                    pass

        if not pending.ran:
            self.report({"ERROR"}, "RISE export failed: Blender did not run the render pass that carries the export.")
            return {"CANCELLED"}
        if pending.error:
            self.report({"ERROR"}, f"RISE export failed: {pending.error}")
            return {"CANCELLED"}
        for warning in pending.warnings:
            print("RISE export warning:", warning)
        if pending.warnings:
            self.report({"WARNING"}, f"RISE: exported {pending.out_path} with {len(pending.warnings)} warning(s); "
                                     "see the system console for the list.")
        else:
            self.report({"INFO"}, f"RISE: exported scene to {pending.out_path}")
        return {"FINISHED"}


EXPORT_RENDER_SLOT_NAME = "RISE export"


# The Render Result slots that have received a REAL render (not an export
# pass), by RNA pointer (stable when other slots are removed): render_pre
# records them.  A render kept in one of them -- the newest, or an older one
# BKE_image_backup_render swapped there -- must never be overwritten by an
# export pass, so the export only reuses "RISE export" slots NOT in this set.
_REAL_RENDER_SLOTS: set = set()


def _render_result_slots():
    image = next((image for image in bpy.data.images if getattr(image, "type", None) == "RENDER_RESULT"), None)
    return getattr(image, "render_slots", None) if image is not None else None


_persistent = getattr(getattr(getattr(bpy, "app", None), "handlers", None), "persistent", lambda fn: fn)


def _slot_key(slot):
    from .blender_compat import rna_key
    return rna_key(slot)


def _rename_rendered_export_slot(key):
    """Main thread (a bpy.app.timers callback): a real render went into a
    "RISE export" slot, so rename it -- the name is the mark that survives
    undo (which re-reads slots, changing their pointers) and add-on reloads
    (which empty _REAL_RENDER_SLOTS), so the export never picks it again."""
    try:
        slots = _render_result_slots()
        for index, slot in enumerate(slots or ()):
            if _slot_key(slot) == key and getattr(slot, "name", "") == EXPORT_RENDER_SLOT_NAME:
                slot.name = "Slot %d" % (index + 1)
    except Exception:
        pass
    return None  # one shot


# Slot keys waiting for _rename_rendered_export_slot.  render_pre runs on
# the render JOB thread for an F12, where registering a bpy.app timer is not
# safe (Blender's timer list is unlocked): the handler only queues the key,
# and _drain_slot_renames -- a timer registered on the main thread with the
# add-on -- does the rename.
import threading as _threading
_PENDING_SLOT_RENAMES: list = []
_PENDING_SLOT_RENAMES_LOCK = _threading.Lock()


def _drain_slot_renames():
    with _PENDING_SLOT_RENAMES_LOCK:
        keys = list(_PENDING_SLOT_RENAMES)
        _PENDING_SLOT_RENAMES.clear()
    for key in keys:
        _rename_rendered_export_slot(key)
    return 0.5  # keep running (persistent, registered in register())


@_persistent
def _track_real_render_slot(scene, *_args):
    from . import engine as engine_module
    if engine_module._PendingSceneExport._armed is not None:
        return  # the export pass itself
    try:
        slots = _render_result_slots()
        if slots is not None and len(slots):
            slot = slots[slots.active_index]
            key = _slot_key(slot)
            _REAL_RENDER_SLOTS.add(key)
            if getattr(slot, "name", "") == EXPORT_RENDER_SLOT_NAME:
                with _PENDING_SLOT_RENAMES_LOCK:
                    _PENDING_SLOT_RENAMES.append(key)
    except Exception:
        pass


def _export_render_slot(slots, active_index=None):
    """Index of the Render Result slot the export pass renders into.

    Reuses the slot an earlier export made (Blender's RenderSlots can add a
    slot but not remove one), so repeated exports do not grow the list --
    but never the ACTIVE slot, nor one a real render ever went into
    (_track_real_render_slot): either may hold a render the export must not
    overwrite, and then a further "RISE export" slot is made.
    """
    for index, slot in enumerate(slots):
        if getattr(slot, "name", "") == EXPORT_RENDER_SLOT_NAME and index != active_index and \
                _slot_key(slot) not in _REAL_RENDER_SLOTS:
            return index
    slots.new(name=EXPORT_RENDER_SLOT_NAME)
    return len(slots) - 1


def _draw_node_view(layout, ntree, output_node, input_name):
    """Draw the node-view template for one output socket.

    The output node is the one the exporter itself translates (material:
    the CYCLES-targeted output, mirroring ``ntreeShaderOutputNode``; world:
    the active World Output), so the panel never shows a different graph
    from the one RISE renders.
    """
    from bpy_extras.node_utils import find_node_input

    if ntree is None or output_node is None:
        layout.label(text="No output node")
        return
    socket = find_node_input(output_node, input_name)
    if socket is None:
        layout.label(text="Incompatible output node")
        return
    layout.template_node_view(ntree, output_node, socket)


def _draw_use_nodes_fallback(layout, idblock) -> bool:
    """Blender 4.x only: offer Use Nodes when the datablock has none.

    Returns True when the caller should stop drawing.  On 5.x node trees are
    mandatory and ``use_nodes`` is deprecated, so it is never read there.
    """
    from .blender_compat import uses_nodes

    if uses_nodes(idblock):
        return False
    if tuple(bpy.app.version) < (5, 0, 0) and hasattr(idblock, "use_nodes"):
        layout.prop(idblock, "use_nodes", icon="NODETREE")
    else:
        layout.label(text="No node tree")
    return True


class RISE_MATERIAL_PT_surface(bpy.types.Panel):
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "material"
    bl_label = "Surface"
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        mat = getattr(context, "material", None)
        return mat is not None and context.engine in cls.COMPAT_ENGINES and not getattr(mat, "grease_pencil", None)

    def draw(self, context):
        from .tangent_bake import find_material_output

        layout = self.layout
        layout.use_property_split = True
        mat = context.material
        if _draw_use_nodes_fallback(layout, mat):
            return
        _draw_node_view(layout, mat.node_tree, find_material_output(mat), "Surface")


class RISE_MATERIAL_PT_volume(bpy.types.Panel):
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "material"
    bl_label = "Volume"
    bl_options = {"DEFAULT_CLOSED"}
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        mat = getattr(context, "material", None)
        if mat is None or context.engine not in cls.COMPAT_ENGINES or getattr(mat, "grease_pencil", None):
            return False
        from .blender_compat import uses_nodes
        return uses_nodes(mat)

    def draw(self, context):
        from .tangent_bake import find_material_output

        layout = self.layout
        layout.use_property_split = True
        mat = context.material
        _draw_node_view(layout, mat.node_tree, find_material_output(mat), "Volume")


class RISE_WORLD_PT_surface(bpy.types.Panel):
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "world"
    bl_label = "Surface"
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        return getattr(context, "world", None) is not None and context.engine in cls.COMPAT_ENGINES

    def draw(self, context):
        from .exporter import _find_world_output

        layout = self.layout
        layout.use_property_split = True
        world = context.world
        if _draw_use_nodes_fallback(layout, world):
            # A node-less 4.x world still exports its colour as a uniform
            # environment light, so keep that colour editable here.
            layout.prop(world, "color")
            return
        _draw_node_view(layout, world.node_tree, _find_world_output(world), "Surface")


class RISE_WORLD_PT_volume(bpy.types.Panel):
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "world"
    bl_label = "Volume"
    bl_options = {"DEFAULT_CLOSED"}
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        world = getattr(context, "world", None)
        if world is None or context.engine not in cls.COMPAT_ENGINES:
            return False
        from .blender_compat import uses_nodes
        return uses_nodes(world)

    def draw(self, context):
        from .exporter import _find_world_output

        layout = self.layout
        layout.use_property_split = True
        world = context.world
        _draw_node_view(layout, world.node_tree, _find_world_output(world), "Volume")


class RISE_LIGHT_PT_light(bpy.types.Panel):
    """The light fields the exporter reads (see exporter.py / light_math.py).

    Blender's only BLENDER_RENDER-compatible light panel (DATA_PT_light)
    draws nothing but the type row, and the full panels are EEVEE/Cycles
    only, so without this RISE users could not edit power, colour, radius,
    angle or area size at all.
    """

    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "data"
    bl_label = "Light"
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        return getattr(context, "light", None) is not None and context.engine in cls.COMPAT_ENGINES

    def draw(self, context):
        layout = self.layout
        light = context.light

        layout.row().prop(light, "type", expand=True)
        layout.use_property_split = True

        col = layout.column()
        if hasattr(light, "use_temperature"):
            heading = col.column(align=True, heading="Temperature")
            row = heading.row(align=True)
            row.use_property_decorate = False
            row.prop(light, "use_temperature", text="")
            sub = row.row()
            sub.active = light.use_temperature
            sub.prop(light, "temperature", text="")
            col.prop(light, "color", text="Tint" if light.use_temperature else "Color")
        else:
            col.prop(light, "color")

        layout.separator()
        col = layout.column()
        col.prop(light, "energy")
        for name in ("exposure", "normalize"):
            if hasattr(light, name):
                col.prop(light, name)

        layout.separator()
        col = layout.column()
        if light.type in {"POINT", "SPOT"}:
            col.prop(light, "shadow_soft_size", text="Radius")
        elif light.type == "SUN":
            col.prop(light, "angle")
        elif light.type == "AREA":
            col.prop(light, "shape")
            sub = col.column(align=True)
            if light.shape in {"SQUARE", "DISK"}:
                sub.prop(light, "size")
            else:
                sub.prop(light, "size", text="Size X")
                sub.prop(light, "size_y", text="Y")
            if hasattr(light, "spread"):
                col.prop(light, "spread")
        if light.type in {"POINT", "SPOT", "SUN"}:
            col.label(text="RISE lights are deltas: size only rescales power when Normalize is off.", icon="INFO")


class RISE_LIGHT_PT_beam_shape(bpy.types.Panel):
    # Stock DATA_PT_spot is parented to DATA_PT_EEVEE_light, which never
    # shows under RISE, so its spot cone controls would be unreachable.
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "data"
    bl_label = "Beam Shape"
    bl_parent_id = "RISE_LIGHT_PT_light"
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        light = getattr(context, "light", None)
        return light is not None and light.type == "SPOT" and context.engine in cls.COMPAT_ENGINES

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        light = context.light
        col = layout.column()
        col.prop(light, "spot_size", text="Spot Size")
        col.prop(light, "spot_blend", text="Blend", slider=True)
        col.prop(light, "show_cone")


class RISE_VIEWLAYER_PT_passes(bpy.types.Panel):
    """The passes RISE writes (see engine.compute_aov_mask / update_render_passes)."""

    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "view_layer"
    bl_label = "Passes"
    COMPAT_ENGINES = {RISEBlenderRenderEngine.bl_idname}

    @classmethod
    def poll(cls, context):
        return context.engine in cls.COMPAT_ENGINES

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        view_layer = context.view_layer
        col = layout.column(heading="Include", align=True)
        col.prop(view_layer, "use_pass_combined")
        col.prop(view_layer, "use_pass_z")
        col.prop(view_layer, "use_pass_normal")
        col.prop(view_layer, "use_pass_diffuse_color", text="Albedo")


CUSTOM_PANELS = (
    RISE_OT_export_risescene,
    RISE_OT_bake_materials,
    RISE_OT_clear_baked_materials,
    RISE_RENDER_PT_settings,
    RISE_RENDER_PT_path_tracing,
    RISE_RENDER_PT_adaptive,
    RISE_RENDER_PT_guiding,
    RISE_RENDER_PT_stability,
    RISE_RENDER_PT_output,
    RISE_RENDER_PT_bridge,
    RISE_RENDER_PT_materials,
    RISE_CAMERA_PT_photographic,
    RISE_MATERIAL_PT_surface,
    RISE_MATERIAL_PT_volume,
    RISE_WORLD_PT_surface,
    RISE_WORLD_PT_volume,
    RISE_LIGHT_PT_light,
    RISE_LIGHT_PT_beam_shape,
    RISE_VIEWLAYER_PT_passes,
)


# Engine-agnostic stock panels whose COMPAT_ENGINES omit BLENDER_RENDER but
# that draw nothing renderer-specific: the material slot list, the material
# preview (fed by bl_use_preview), and the camera depth-of-field panels the
# exporter reads (focus object / distance, f-stop).  Surface / Volume /
# World / Light / Passes get RISE-specific panels above instead, because the
# stock ones pick EEVEE-targeted outputs or show passes RISE does not write.
_EXTRA_STOCK_PANELS = (
    "EEVEE_MATERIAL_PT_context_material",
    "MATERIAL_PT_preview",
    "DATA_PT_camera_dof",
    "DATA_PT_camera_dof_aperture",
)


def _builtin_panels():
    exclude_panels = {
        "VIEWLAYER_PT_filter",
        # Draws only the light type row; RISE_LIGHT_PT_light replaces it.
        "DATA_PT_light",
        # Child of DATA_PT_EEVEE_light; RISE_LIGHT_PT_beam_shape replaces it.
        "DATA_PT_spot",
    }

    subclasses = bpy.types.Panel.__subclasses__()
    # Some stock panels reuse another panel's COMPAT_ENGINES *set object*
    # (NODE_DATA_PT_light assigns DATA_PT_light's), so adding the engine to
    # one adds it to both.  Find every panel sharing an excluded panel's set
    # by marking those sets with a sentinel for the duration of the scan.
    sentinel = "__RISE_EXCLUDED_PANEL_PROBE__"
    marked = []
    for panel in subclasses:
        compat_engines = getattr(panel, "COMPAT_ENGINES", None)
        if panel.__name__ in exclude_panels and isinstance(compat_engines, set):
            compat_engines.add(sentinel)
            marked.append(compat_engines)
    try:
        panels = []
        for panel in subclasses:
            compat_engines = getattr(panel, "COMPAT_ENGINES", None)
            if not compat_engines or panel.__name__ in exclude_panels or sentinel in compat_engines:
                continue
            if "BLENDER_RENDER" in compat_engines or panel.__name__ in _EXTRA_STOCK_PANELS:
                panels.append(panel)
    finally:
        for compat_engines in marked:
            compat_engines.discard(sentinel)
    return panels


def _export_menu_entry(self, context):
    self.layout.operator(RISE_OT_export_risescene.bl_idname, text="RISE Scene (.RISEscene)")


def register():
    for panel in CUSTOM_PANELS:
        bpy.utils.register_class(panel)

    for panel in _builtin_panels():
        panel.COMPAT_ENGINES.add(RISEBlenderRenderEngine.bl_idname)

    export_menu = getattr(bpy.types, "TOPBAR_MT_file_export", None)
    if export_menu is not None:
        export_menu.append(_export_menu_entry)

    handlers = getattr(getattr(bpy.app, "handlers", None), "render_pre", None)
    if handlers is not None and _track_real_render_slot not in handlers:
        handlers.append(_track_real_render_slot)
    timers = getattr(getattr(bpy, "app", None), "timers", None)
    if timers is not None and not timers.is_registered(_drain_slot_renames):
        timers.register(_drain_slot_renames, first_interval=0.5, persistent=True)


def unregister():
    timers = getattr(getattr(bpy, "app", None), "timers", None)
    if timers is not None and timers.is_registered(_drain_slot_renames):
        timers.unregister(_drain_slot_renames)
    handlers = getattr(getattr(bpy.app, "handlers", None), "render_pre", None)
    if handlers is not None and _track_real_render_slot in handlers:
        handlers.remove(_track_real_render_slot)
    export_menu = getattr(bpy.types, "TOPBAR_MT_file_export", None)
    if export_menu is not None:
        export_menu.remove(_export_menu_entry)

    for panel in _builtin_panels():
        panel.COMPAT_ENGINES.discard(RISEBlenderRenderEngine.bl_idname)

    for panel in reversed(CUSTOM_PANELS):
        bpy.utils.unregister_class(panel)
