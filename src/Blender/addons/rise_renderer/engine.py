import array
import bpy
import math
import threading
import time

from . import bridge, exporter, material_bake, viewport
from .properties import addon_preferences


# Phase 7b — the auto-dispatcher's most recent resolution, surfaced in the
# Properties > Render panel (ui.py).  Process-wide + transient (not per-scene,
# not saved); set after each render in RISEBlenderRenderEngine.render().
_LAST_AUTO_RESOLUTION = {"is_auto": False, "integrator": "", "reason": ""}

# Process-wide count of active FINAL renders (F12 / animation / export
# pass; material previews are not counted, see render()).  While > 0, the
# interactive 3D Viewport's `view_update` defers re-exporting (it retries
# when the render ends) and `view_draw` keeps drawing its cached frame.
_ACTIVE_RENDERS_LOCK = threading.Lock()
_ACTIVE_RENDERS = 0
# Every render() call and every render worker (which can outlive its call),
# material previews included (which _ACTIVE_RENDERS leaves out):
# unregister() must not tear the native bridge down under one.
_NATIVE_RENDER_WORKERS = 0


def _scene_frame(scene):
    """(frame, subframe), or None when the scene cannot say."""
    try:
        return (int(scene.frame_current), round(float(scene.frame_subframe), 6))
    except Exception:
        return None


def _is_render_active() -> bool:
    with _ACTIVE_RENDERS_LOCK:
        return _ACTIVE_RENDERS > 0


# Held while anything runs exporter.export_scene.  A final render's job
# thread and the viewport's main-thread view_update must never export at
# the same time (both read datablocks, and a linked-Tangent bake creates
# and removes scenes in bpy.data): render() waits for it, view_update only
# tries it and defers when it is taken.  _is_render_active() alone is a
# check, not exclusion -- an F12 can start after view_update has checked.
_EXPORT_LOCK = threading.Lock()


def get_last_auto_resolution():
    """The {is_auto, integrator, reason} of the most recent render's auto
    dispatcher, for the UI panel.  is_auto is False for a non-auto rasterizer."""
    return dict(_LAST_AUTO_RESOLUTION)


def _format_duration(seconds: float) -> str:
    """Format a duration in Blender/Cycles render-header timecode form:
    ``MM:SS.CC`` below one hour, ``HH:MM:SS.CC`` at or above one hour.
    Non-finite or negative inputs clamp to ``00:00.00``."""
    if not isinstance(seconds, (int, float)) or not math.isfinite(seconds) or seconds <= 0.0:
        return "00:00.00"
    clamped = min(float(seconds), 359999.99)
    total_cs = int(round(clamped * 100.0))
    cs = total_cs % 100
    total_s = total_cs // 100
    s = total_s % 60
    m = (total_s // 60) % 60
    h = total_s // 3600
    if h > 0:
        return f"{h:02d}:{m:02d}:{s:02d}.{cs:02d}"
    return f"{m:02d}:{s:02d}.{cs:02d}"


def _live_remaining_seconds(
    remaining_seconds: float,
    has_remaining: bool,
    received_at: float,
    now: float,
) -> float:
    """Count down a RenderETAEstimator remaining-time snapshot in real time
    between progress callbacks (mirrors RISE::RenderETAEstimator::RemainingSeconds)."""
    if not has_remaining or not math.isfinite(remaining_seconds):
        return -1.0
    dt = max(0.0, float(now) - float(received_at))
    return max(0.0, float(remaining_seconds) - dt)


def _normalize_stage_title(title: str) -> str:
    cleaned = (title or "").strip().rstrip(":").strip()
    return cleaned or "Rendering"


def _format_render_status(
    title: str,
    progress: float,
    remaining_seconds: float,
    has_remaining: bool,
) -> str:
    """Build the non-empty ``info`` string for ``RenderEngine.update_stats("", info)``.

    Keeping ``info`` non-empty activates Blender's live elapsed ``Time:`` readout
    in the Render View header (and prints clean ``Fra: N | <info>`` lines in
    background mode); passing ``""`` for ``stats`` matches Cycles and avoids
    replacing the stats column with a static engine label."""
    stage = _normalize_stage_title(title)
    has_pct = isinstance(progress, (int, float)) and math.isfinite(progress) and progress >= 0.0
    if has_pct:
        pct = max(0, min(100, int(progress * 100.0)))
        stage_text = f"{stage} {pct}%"
    else:
        stage_text = stage

    if (
        has_remaining
        and isinstance(remaining_seconds, (int, float))
        and math.isfinite(remaining_seconds)
        and (not has_pct or progress < 1.0)
    ):
        return f"Remaining: {_format_duration(max(0.0, remaining_seconds))} | {stage_text}"
    return stage_text


def _should_refresh_stats(
    *,
    is_background: bool,
    stage_changed: bool,
    pct_changed: bool,
    eta_became_ready: bool,
    elapsed_since_update: float,
    status_interval: float = 0.25,
) -> bool:
    """Decide whether to emit a new ``RenderEngine.update_stats`` call.

    In GUI mode, refreshes on every stage change, at least every
    ``status_interval`` seconds (keeping Blender's ``Time:`` and ``Remaining:``
    ticking smoothly), or promptly when integer percentage advances.
    In headless/background mode, refreshes only on meaningful transitions
    (stage change, percentage advance, or ETA warmup completion) so stdout
    stays clean."""
    if stage_changed:
        return True
    if is_background:
        return pct_changed or eta_became_ready
    if elapsed_since_update >= status_interval:
        return True
    if pct_changed and elapsed_since_update >= 0.05:
        return True
    return eta_became_ready


def apply_preview_overrides(render_settings) -> None:
    """Tune a ``RenderSettingsData`` instance for Blender's material/world preview.

    Material and world preview balls are small thumbnails rendered via
    ``RenderEngine.render()`` with ``self.is_preview == True``.  Running them
    with full final-frame budgets (high SPP, MLT bootstrap, Auto probe,
    path-guiding training passes, progressive updates) stalls the UI.
    This mutates only the transient exported ``RenderSettingsData`` copy,
    never the user's ``scene.rise`` properties.
    """
    render_settings.pixel_samples = min(max(int(render_settings.pixel_samples), 1), 16)
    render_settings.light_samples = 1
    render_settings.max_recursion = min(max(int(render_settings.max_recursion), 1), 4)
    # Keep PT Spectral if explicitly chosen (e.g. previewing dispersion);
    # otherwise use direct PT Pel to skip Auto probing, VCM photon passes,
    # and MLT bootstrap.
    if int(getattr(render_settings, "rasterizer_kind", 1)) != 2:
        render_settings.rasterizer_kind = 1
        render_settings.use_path_tracing = True
    render_settings.sms_enabled = False
    render_settings.adaptive_max_samples = 0
    render_settings.path_guiding_enabled = False
    render_settings.progressive_enabled = False
    if getattr(render_settings, "oidn_denoise", False):
        render_settings.oidn_quality = 3      # Fast
        render_settings.oidn_prefilter = 0    # Fast


def compute_aov_mask(view_layer) -> int:
    """Build the ``bridge.AOV_*`` bitmask from a Blender ViewLayer's pass toggles."""
    if view_layer is None:
        return 0
    mask = 0
    if getattr(view_layer, "use_pass_z", False):
        mask |= bridge.AOV_DEPTH
    if getattr(view_layer, "use_pass_normal", False):
        mask |= bridge.AOV_NORMAL
    if getattr(view_layer, "use_pass_diffuse_color", False):
        mask |= bridge.AOV_ALBEDO
    return mask


class RISEBlenderRenderEngine(bpy.types.RenderEngine):
    bl_idname = "RISE_RENDER"
    bl_label = "RISE"
    bl_use_preview = True
    # RISE translates the stock Cycles/EEVEE shader-node graphs, so the
    # Shader Editor must stay available.  The RNA default is True ("custom
    # nodes"), and Blender's shader_tree_poll then hides every shader node
    # tree for any engine other than Cycles.
    bl_use_shading_nodes_custom = False

    @staticmethod
    def _set_pass_rect(render_pass, pixels, channels: int = 4):
        try:
            render_pass.rect = pixels
        except TypeError:
            if channels == 1:
                render_pass.rect = [(v,) for v in pixels]
            else:
                render_pass.rect = [
                    tuple(pixels[index:index + channels])
                    for index in range(0, len(pixels), channels)
                ]

    @staticmethod
    def _extract_flipped_region_channels(
        pixels,
        full_width,
        full_height,
        channels,
        crop_left,
        crop_top,
        crop_width,
        crop_height,
    ):
        expected_full = full_width * full_height * channels
        if (
            full_width <= 0
            or full_height <= 0
            or channels <= 0
            or crop_width <= 0
            or crop_height <= 0
            or len(pixels) != expected_full
        ):
            return pixels

        cropped = array.array("f", [0.0]) * (crop_width * crop_height * channels)
        dst_row_values = crop_width * channels
        src_row_stride = full_width * channels
        for row in range(crop_height):
            src_y = crop_top + row
            if src_y < 0 or src_y >= full_height:
                continue
            src_x0 = max(crop_left, 0)
            src_x1 = min(crop_left + crop_width, full_width)
            if src_x1 <= src_x0:
                continue
            copy_values = (src_x1 - src_x0) * channels
            src_base = src_y * src_row_stride + src_x0 * channels
            # Blender render passes expect rows in bottom-up order.
            dst_y = crop_height - 1 - row
            dst_base = dst_y * dst_row_values + (src_x0 - crop_left) * channels
            cropped[dst_base:dst_base + copy_values] = array.array(
                "f", pixels[src_base:src_base + copy_values]
            )
        return cropped

    @staticmethod
    def _extract_flipped_region(
        pixels,
        full_width,
        full_height,
        crop_left,
        crop_top,
        crop_width,
        crop_height,
    ):
        return RISEBlenderRenderEngine._extract_flipped_region_channels(
            pixels, full_width, full_height, 4, crop_left, crop_top, crop_width, crop_height
        )

    @staticmethod
    def _flip_full_image_rows(pixels, width, height):
        return RISEBlenderRenderEngine._extract_flipped_region(
            pixels, width, height, 0, 0, width, height
        )

    @staticmethod
    def _apply_region_to_buffer(
        buffer,
        rgba16_bytes,
        region_width,
        region_height,
        full_width,
        full_height,
        region_top,
        region_left,
        crop_left=0,
        crop_top=0,
        crop_width=None,
        crop_height=None,
    ):
        if crop_width is None:
            crop_width = full_width
        if crop_height is None:
            crop_height = full_height
        if (
            region_width <= 0
            or region_height <= 0
            or full_width <= 0
            or full_height <= 0
            or crop_width <= 0
            or crop_height <= 0
        ):
            return

        if (
            region_left < 0
            or region_top < 0
            or (region_left + region_width) > full_width
            or (region_top + region_height) > full_height
        ):
            return

        values = array.array("H")
        values.frombytes(rgba16_bytes)
        expected_value_count = region_width * region_height * 4
        if len(values) != expected_value_count:
            return

        # Clip incoming full-frame tile against the active crop window.
        x0 = max(region_left, crop_left)
        x1 = min(region_left + region_width, crop_left + crop_width)
        y0 = max(region_top, crop_top)
        y1 = min(region_top + region_height, crop_top + crop_height)
        if x1 <= x0 or y1 <= y0:
            return

        scale = 1.0 / 65535.0
        copy_cols = x1 - x0
        for full_y in range(y0, y1):
            src_row = full_y - region_top
            src_col = x0 - region_left
            src_base = (src_row * region_width + src_col) * 4
            # Blender render passes expect rows in bottom-up order.
            dst_row = crop_height - 1 - (full_y - crop_top)
            dst_col = x0 - crop_left
            dst_base = (dst_row * crop_width + dst_col) * 4
            for offset in range(copy_cols * 4):
                buffer[dst_base + offset] = values[src_base + offset] * scale

    def update_render_passes(self, scene, render_layer):
        if getattr(render_layer, "use_pass_combined", True):
            self.register_pass(scene, render_layer, "Combined", 4, "RGBA", "COLOR")
        if getattr(render_layer, "use_pass_z", False):
            self.register_pass(scene, render_layer, "Depth", 1, "Z", "VALUE")
        if getattr(render_layer, "use_pass_normal", False):
            self.register_pass(scene, render_layer, "Normal", 3, "XYZ", "VECTOR")
        if getattr(render_layer, "use_pass_diffuse_color", False):
            self.register_pass(scene, render_layer, "DiffCol", 3, "RGB", "COLOR")

    def render(self, depsgraph):
        # Counted for the WHOLE call, export phase included: the viewport's
        # view_update must not run the exporter while this render's own
        # export reads the same data (it defers instead).  The worker thread
        # keeps its own count too, for the case where the poll loop exits
        # early and leaves the worker running.  A MATERIAL PREVIEW is not
        # counted: it exports the preview scene (its own Main), _EXPORT_LOCK
        # already keeps the two exports apart, and counting it would defer --
        # and so turn into full re-exports -- every viewport edit made while
        # the frequent preview / icon jobs run.
        global _ACTIVE_RENDERS, _NATIVE_RENDER_WORKERS
        counted = not bool(getattr(self, "is_preview", False))
        with _ACTIVE_RENDERS_LOCK:
            _NATIVE_RENDER_WORKERS += 1
            if counted:
                _ACTIVE_RENDERS += 1
        try:
            return self._render(depsgraph)
        finally:
            with _ACTIVE_RENDERS_LOCK:
                _NATIVE_RENDER_WORKERS = max(0, _NATIVE_RENDER_WORKERS - 1)
                if counted:
                    _ACTIVE_RENDERS = max(0, _ACTIVE_RENDERS - 1)

    def _render(self, depsgraph):
        preferences = addon_preferences()
        bridge_path = preferences.bridge_library_path if preferences else None

        # A material-preview render must not consume an armed export.
        pending_export, skip_pass = (None, False) if bool(getattr(self, "is_preview", False)) else \
            _PendingSceneExport.claim(depsgraph)
        if skip_pass:
            return  # another view layer of the export pass: no real render
        if pending_export is not None:
            # rise.export_risescene runs the export as a render pass: only
            # here does Blender hand over a RENDER-mode depsgraph (render
            # modifier levels, render visibility), so the file matches F12.
            pending_export.run(depsgraph, bridge_path, camera_override=getattr(self, "camera_override", None))
            return

        try:
            # Material-bake gate: detect complex Cycles material graphs
            # with viable proxies and missing/mismatched attempted fingerprints; then
            # abort with a clear, actionable message pointing at the
            # `rise.bake_materials` operator.
            #
            # Rationale for the two-click UX over auto-bake-on-render:
            # `bpy.ops.object.bake` was designed to run from a user
            # click in a 3D View, not from inside a render callback.
            # We tried wiring an auto-bake into the `render_init`
            # handler with full `bpy.context.temp_override`, and hit
            # four cascading Blender-API failure modes — engine-swap
            # vtable corruption, restricted-context AttributeError on
            # `selected_objects`, `hide_render`-blocked instanced
            # objects, and finally a libc malloc double-free on the
            # bake-target image teardown.  Each fix unlocked the next;
            # the auto-bake-on-render architecture is fundamentally
            # fighting the bake operator's preconditions. These are historical
            # failed attempts; the supported channel workflow is the manual
            # operator, independent of the automatic Tangent child bake.
            scene = depsgraph.scene
            is_preview = bool(getattr(self, "is_preview", False))
            # Skip the manual material-bake gate during Properties preview
            # renders so inspecting a complex material never error-spams the UI.
            missing = (
                []
                if is_preview
                else [
                    mat.name
                    for mat in material_bake.materials_needing_bake(scene, depsgraph=depsgraph)
                ]
            )
            if missing:
                names = ", ".join(missing[:3])
                if len(missing) > 3:
                    names += f", … +{len(missing) - 3} more"
                msg = (
                    f"RISE: {len(missing)} procedural material(s) need baking "
                    f"({names}). Click Properties → Render → RISE Material "
                    f"Baking → Bake Procedural Materials, then re-render."
                )
                self.report({"ERROR"}, msg)
                self.error_set(msg)
                return

            self.update_stats("", "Exporting scene")
            with _EXPORT_LOCK:
                scene_data, render_settings = exporter.export_scene(
                    depsgraph, camera_override=getattr(self, "camera_override", None))
            if is_preview:
                apply_preview_overrides(render_settings)
                render_settings.aov_mask = 0
            else:
                view_layer = getattr(depsgraph, "view_layer_eval", None)
                if view_layer is None:
                    vls = getattr(scene, "view_layers", None)
                    view_layer = vls[0] if vls else None
                render_settings.aov_mask = compute_aov_mask(view_layer)

            if not is_preview:
                for warning in scene_data.warnings:
                    self.report({"WARNING"}, warning)

            self.update_stats("", "Building scene")
        except Exception as exc:
            message = str(exc)
            self.report({"ERROR"}, message)
            self.error_set(message)
            return

        state_lock = threading.Lock()
        cancel_requested = threading.Event()
        progress_state = {
            "seq": 0,
            "progress": -1.0,
            "elapsed": 0.0,
            "remaining": -1.0,
            "has_remaining": False,
            "title": "Building scene",
            "received_at": time.monotonic(),
        }
        preview_state = {"payloads": []}
        final_state = {"done": False, "image": None, "error": None}
        if getattr(render_settings, "use_region", False):
            crop_left = int(render_settings.region_left)
            crop_top = int(render_settings.region_top)
            crop_width = int(render_settings.region_right) - crop_left + 1
            crop_height = int(render_settings.region_bottom) - crop_top + 1
        else:
            crop_left = 0
            crop_top = 0
            crop_width = int(render_settings.width)
            crop_height = int(render_settings.height)
        result = self.begin_result(0, 0, crop_width, crop_height)
        # Always match Blender's allocated pass extents (guards against any
        # 1px border rounding edge case between Python and Blender C), and
        # keep the rasterizer's region bounds synchronized before rendering.
        crop_width = int(result.resolution_x)
        crop_height = int(result.resolution_y)
        if getattr(render_settings, "use_region", False) and crop_width > 0 and crop_height > 0:
            render_settings.region_right = min(int(render_settings.width) - 1, crop_left + crop_width - 1)
            render_settings.region_bottom = min(int(render_settings.height) - 1, crop_top + crop_height - 1)
        preview_buffer = array.array("f", [0.0]) * (crop_width * crop_height * 4)
        layer = result.layers[0].passes["Combined"]

        def _queue_progress_info(progress_value, elapsed_seconds, remaining_seconds, has_remaining, title):
            now_mono = time.monotonic()
            with state_lock:
                progress_state["seq"] += 1
                progress_state["progress"] = float(progress_value)
                progress_state["elapsed"] = float(elapsed_seconds)
                progress_state["remaining"] = float(remaining_seconds)
                progress_state["has_remaining"] = bool(has_remaining)
                if title:
                    progress_state["title"] = title
                progress_state["received_at"] = now_mono
            return not cancel_requested.is_set()

        def _queue_image(rgba16_bytes, region_width, region_height, full_width, full_height, region_top, region_left):
            with state_lock:
                preview_state["payloads"].append(
                    (
                        rgba16_bytes,
                        region_width,
                        region_height,
                        full_width,
                        full_height,
                        region_top,
                        region_left,
                    )
                )
            return not cancel_requested.is_set()

        def _render_worker():
            global _ACTIVE_RENDERS, _NATIVE_RENDER_WORKERS
            try:
                image = bridge.render_scene(
                    scene_data,
                    render_settings,
                    bridge_path=bridge_path,
                    progress_info=_queue_progress_info,
                    image_update=_queue_image,
                )
                with state_lock:
                    final_state["image"] = image
                    final_state["done"] = True
            except Exception as exc:
                with state_lock:
                    final_state["error"] = str(exc)
                    final_state["done"] = True
            finally:
                with _ACTIVE_RENDERS_LOCK:
                    _NATIVE_RENDER_WORKERS = max(0, _NATIVE_RENDER_WORKERS - 1)
                    if not is_preview:
                        _ACTIVE_RENDERS = max(0, _ACTIVE_RENDERS - 1)

        global _ACTIVE_RENDERS, _NATIVE_RENDER_WORKERS
        worker = threading.Thread(target=_render_worker, name="RISEBridgeRender", daemon=True)
        with _ACTIVE_RENDERS_LOCK:
            _NATIVE_RENDER_WORKERS += 1
            if not is_preview:
                _ACTIVE_RENDERS += 1
        try:
            worker.start()
        except Exception:
            with _ACTIVE_RENDERS_LOCK:
                _NATIVE_RENDER_WORKERS = max(0, _NATIVE_RENDER_WORKERS - 1)
                if not is_preview:
                    _ACTIVE_RENDERS = max(0, _ACTIVE_RENDERS - 1)
            raise

        last_progress_seq = -1
        last_stats_update = time.monotonic()
        last_stats_title = "Building scene"
        last_stats_pct = -1
        last_stats_has_remaining = False
        last_preview_update = 0.0
        status_interval = 0.25
        preview_interval = 0.1
        preview_dirty = False
        is_background = bool(getattr(bpy.app, "background", False))

        while True:
            with state_lock:
                progress_seq = progress_state["seq"]
                progress_value = progress_state["progress"]
                remaining_seconds = progress_state["remaining"]
                has_remaining = progress_state["has_remaining"]
                progress_title = progress_state["title"]
                received_at = progress_state["received_at"]
                preview_payloads = preview_state["payloads"]
                preview_state["payloads"] = []
                done = final_state["done"]
                image = final_state["image"]
                error = final_state["error"]

            now = time.monotonic()

            if progress_seq != last_progress_seq:
                last_progress_seq = progress_seq
                if progress_value >= 0.0 and math.isfinite(progress_value):
                    self.update_progress(max(0.0, min(progress_value, 1.0)))

            pct = (
                max(0, min(100, int(progress_value * 100.0)))
                if (progress_value >= 0.0 and math.isfinite(progress_value))
                else -1
            )
            stage_changed = progress_title != last_stats_title
            pct_changed = pct != last_stats_pct
            eta_became_ready = bool(has_remaining and not last_stats_has_remaining)
            if _should_refresh_stats(
                is_background=is_background,
                stage_changed=stage_changed,
                pct_changed=pct_changed,
                eta_became_ready=eta_became_ready,
                elapsed_since_update=now - last_stats_update,
                status_interval=status_interval,
            ):
                live_remaining = _live_remaining_seconds(
                    remaining_seconds,
                    has_remaining,
                    received_at,
                    now,
                )
                status_text = _format_render_status(
                    progress_title,
                    progress_value,
                    live_remaining,
                    has_remaining,
                )
                self.update_stats("", status_text)
                last_stats_update = now
                last_stats_title = progress_title
                last_stats_pct = pct
                last_stats_has_remaining = bool(has_remaining)

            if preview_payloads:
                for payload in preview_payloads:
                    self._apply_region_to_buffer(
                        preview_buffer,
                        *payload,
                        crop_left=crop_left,
                        crop_top=crop_top,
                        crop_width=crop_width,
                        crop_height=crop_height,
                    )
                preview_dirty = True

            if preview_dirty and (now - last_preview_update) >= preview_interval:
                last_preview_update = now
                self._set_pass_rect(layer, preview_buffer)
                self.update_result(result)
                preview_dirty = False

            if done:
                break

            if self.test_break():
                cancel_requested.set()

            time.sleep(0.01)

        worker.join(timeout=0.1)

        if error:
            self.end_result(result, cancel=True)
            if cancel_requested.is_set() and "canceled" in error.lower():
                self.update_stats("", "Canceled")
                return

            self.report({"ERROR"}, error)
            self.error_set(error)
            return

        # ABI v9 — non-fatal diagnostics from the native side (a groom
        # whose .hair file went missing, a hair material RISE refused).
        # Same channel the exporter's own warnings use, so the artist
        # sees one list regardless of which half produced the message.
        if not is_preview:
            for warning in getattr(image, "warnings", ()) or ():
                self.report({"WARNING"}, warning)

        self._set_pass_rect(
            layer,
            self._extract_flipped_region(
                image.rgba,
                image.width,
                image.height,
                crop_left,
                crop_top,
                crop_width,
                crop_height,
            ),
        )
        passes = result.layers[0].passes
        if getattr(image, "aov_depth", None) is not None and "Depth" in passes:
            self._set_pass_rect(
                passes["Depth"],
                self._extract_flipped_region_channels(
                    image.aov_depth, image.width, image.height, 1,
                    crop_left, crop_top, crop_width, crop_height,
                ),
                channels=1,
            )
        if getattr(image, "aov_normal", None) is not None and "Normal" in passes:
            self._set_pass_rect(
                passes["Normal"],
                self._extract_flipped_region_channels(
                    image.aov_normal, image.width, image.height, 3,
                    crop_left, crop_top, crop_width, crop_height,
                ),
                channels=3,
            )
        if getattr(image, "aov_albedo", None) is not None and "DiffCol" in passes:
            self._set_pass_rect(
                passes["DiffCol"],
                self._extract_flipped_region_channels(
                    image.aov_albedo, image.width, image.height, 3,
                    crop_left, crop_top, crop_width, crop_height,
                ),
                channels=3,
            )
        self.update_result(result)
        self.end_result(result)

        self.update_progress(1.0)

        # Phase 7b — surface the auto-dispatcher's resolution: the render stats
        # line + an INFO report (Blender info bar / console), and stash it for
        # the Properties panel (ui.py reads get_last_auto_resolution()).
        # Do not clobber the main render's Auto status during preview renders.
        global _LAST_AUTO_RESOLUTION
        if is_preview:
            self.update_stats("", f"RISE Preview  \u00b7  {image.width} x {image.height}")
        elif getattr(image, "is_auto", False) and image.resolved_integrator:
            summary = f"Auto \u2192 {image.resolved_integrator.upper()}"
            _LAST_AUTO_RESOLUTION = {
                "is_auto": True,
                "integrator": image.resolved_integrator,
                "reason": image.resolve_reason,
            }
            self.update_stats("", f"RISE  \u00b7  {image.width} x {image.height}  \u00b7  {summary}")
            self.report({"INFO"}, f"RISE: {summary} ({image.resolve_reason})")
        else:
            _LAST_AUTO_RESOLUTION = {"is_auto": False, "integrator": "", "reason": ""}
            self.update_stats("", f"RISE  \u00b7  {image.width} x {image.height}")

    # ------------------------------------------------------------------
    # Interactive 3D Viewport rendering (view_update / view_draw): the
    # session since ABI v27, in-place moves since v28 (viewport.py)
    # ------------------------------------------------------------------

    @staticmethod
    def _viewport_camera_key(cam) -> tuple:
        """Every field of the camera payload, floats rounded to 5 places.

        Camera-view renders carry the camera's DOF, exposure and focus, so
        the key must change when any of them does (a camera datablock edit
        is not a depsgraph rebuild trigger: the view is re-read each draw).
        """
        import dataclasses

        def norm(value):
            if isinstance(value, float):
                return round(value, 5)
            if isinstance(value, (tuple, list)):
                return tuple(norm(v) for v in value)
            return value

        if dataclasses.is_dataclass(cam):
            return tuple(norm(v) for v in dataclasses.astuple(cam))
        return tuple(norm(v) for v in vars(cam).values())

    def _stop_viewport_renderer(self):
        # Called through the class (never self.method): an engine Blender
        # has freed raises ReferenceError on ANY attribute lookup.
        state = _engine_state(self)
        renderer = state.pop("_viewport_renderer", None)
        for name in ("_viewport_records", "_viewport_settings", "_viewport_texture", "_viewport_texture_serial"):
            state[name] = None
        if renderer is not None:
            renderer.stop()


    def __del__(self):
        try:
            RISEBlenderRenderEngine._stop_viewport_renderer(self)
        except Exception:
            pass

    def _ensure_viewport_renderer(self, context):
        renderer = getattr(self, "_viewport_renderer", None)
        if renderer is None or not renderer.alive:
            preferences = addon_preferences(context) if context is not None else None
            bridge_path = preferences.bridge_library_path if preferences else None
            renderer = viewport.ViewportRenderer(bridge_path=bridge_path)
            self._viewport_renderer = renderer
            self._viewport_records = None
            # A new worker has no session: nothing may skip its first export.
            self._viewport_failed_snapshot = None
            self._viewport_export_snapshot = None
            # A new worker's frame serials restart at 1: never let one match
            # the texture uploaded from the previous worker.
            self._viewport_texture = None
            self._viewport_texture_serial = None
            _RedrawPump.add(self)
        return renderer

    def _plan_viewport_update(self, depsgraph):
        """``None`` (nothing to do), a ``{RISE object: matrix}`` move map, or
        ``"full"`` -- see viewport.classify_depsgraph_updates and
        exporter.plan_viewport_transform_update."""
        records = getattr(self, "_viewport_records", None)
        renderer = getattr(self, "_viewport_renderer", None)
        if records is None or renderer is None or renderer.build_failed:
            # No export to move objects in, or the last one never became a
            # session (moves would wait forever): only a full export helps --
            # unless the last export FAILED on this very state and nothing
            # it reads has changed (a selection click, a no-op drag step),
            # when it would only fail the same way again.
            failed = getattr(self, "_viewport_failed_snapshot", None)
            if renderer is not None and renderer.build_failed:
                # The snapshot of the export that was SUBMITTED (moves planned
                # while it built advance _viewport_snapshot, but were lost).
                failed = getattr(self, "_viewport_export_snapshot", None)
            if failed is not None and renderer is not None:
                frame = _scene_frame(depsgraph.scene)
                frame_changed = frame != getattr(self, "_viewport_frame", None)
                self._viewport_frame = frame
                kind = viewport.classify_depsgraph_updates(depsgraph.updates, frame_changed=frame_changed,
                                                           instancers=lambda: exporter.viewport_snapshot_instancers(failed))
                if kind != viewport.UPDATE_FULL and \
                        _render_settings_fingerprint(depsgraph.scene) == getattr(self, "_viewport_settings", None) and \
                        exporter.scan_viewport_instance_snapshot(depsgraph) == failed:
                    return None
            return "full"
        frame = _scene_frame(depsgraph.scene)
        frame_changed = frame != getattr(self, "_viewport_frame", None)
        self._viewport_frame = frame
        kind = viewport.classify_depsgraph_updates(
            depsgraph.updates, frame_changed=frame_changed,
            # Lazy: built only for a Grease Pencil update.
            instancers=lambda: exporter.viewport_snapshot_instancers(getattr(self, "_viewport_snapshot", None)))
        if kind == viewport.UPDATE_FULL:
            return "full"
        if kind == viewport.UPDATE_NONE:
            return None
        if _render_settings_fingerprint(depsgraph.scene) != getattr(self, "_viewport_settings", None):
            return "full"
        snapshot = exporter.scan_viewport_instance_snapshot(depsgraph)
        previous = getattr(self, "_viewport_snapshot", None)
        if snapshot == previous:
            return None  # nothing tracked moved (a selection click), colliding keys or not
        if exporter.viewport_shading_changed(previous, snapshot):
            return "full"  # an object-level shading input changed (or the instance set did)
        scanned = exporter.viewport_transforms_from_snapshot(snapshot)
        moves = exporter.plan_viewport_transform_update(records, scanned)
        if moves is None:
            return "full"
        self._viewport_snapshot = snapshot
        if not moves:
            return None
        for record in records:
            record.transform = scanned[record.key]
        return moves

    def view_update(self, context, depsgraph):
        """Bring the viewport's native scene up to date with the depsgraph.

        Runs on Blender's main thread, so it only exports: a transform-only
        change becomes an in-place move (ABI v28), anything else a full
        export handed to the background worker, and a change the viewport
        cannot see (a selection) nothing at all.
        """
        if _is_render_active() or not _EXPORT_LOCK.acquire(blocking=False):
            self._defer_viewport_update()
            return
        try:
            self._view_update_locked(context, depsgraph)
        finally:
            _EXPORT_LOCK.release()

    def _defer_viewport_update(self):
        # The exporter must not run while a final render is exporting or
        # rendering; _RedrawPump asks Blender for a fresh view_update once it
        # ends.  That retry cannot see THIS update (Blender clears
        # depsgraph.updates once the update is delivered), so it must
        # export in full.
        self._viewport_needs_update = True
        self._viewport_records = None
        self._viewport_failed_snapshot = None  # the unseen update may have fixed it
        self._viewport_snapshot = None          # ...or changed anything: compare against nothing
        self._viewport_export_snapshot = None
        _RedrawPump.add(self)

    def _view_update_locked(self, context, depsgraph):
        self._viewport_needs_update = False
        renderer = self._ensure_viewport_renderer(context)
        try:
            plan = self._plan_viewport_update(depsgraph)
        except Exception:
            plan = "full"  # an unexpected depsgraph shape: a full export is always correct
        if plan is None:
            return
        if plan != "full":
            renderer.submit_moves(plan)
            return
        try:
            scene_data, render_settings = exporter.export_scene(depsgraph, allow_missing_camera=True)
        except Exception as exc:
            self._viewport_records = None
            try:
                self._viewport_failed_snapshot = exporter.scan_viewport_instance_snapshot(depsgraph)
                self._viewport_settings = _render_settings_fingerprint(depsgraph.scene)
                self._viewport_frame = _scene_frame(depsgraph.scene)
            except Exception:
                self._viewport_failed_snapshot = None
            self._viewport_error = str(exc)
            self.update_stats("", f"RISE Viewport error: {exc}")
            return
        self._viewport_error = None
        self._viewport_failed_snapshot = None
        self._viewport_records = list(scene_data.viewport_instances)
        try:
            self._viewport_snapshot = exporter.scan_viewport_instance_snapshot(depsgraph)
        except Exception:
            self._viewport_snapshot = None
        self._viewport_export_snapshot = self._viewport_snapshot
        self._viewport_frame = _scene_frame(depsgraph.scene)
        self._viewport_settings = _render_settings_fingerprint(depsgraph.scene)
        renderer.submit_scene(scene_data, render_settings)

    def view_draw(self, context, depsgraph):
        """Request the current view from the worker and draw the newest frame."""
        renderer = getattr(self, "_viewport_renderer", None)
        if renderer is not None and not renderer.alive:
            # The worker died (an uncaught error): drop it so the full
            # export view_update now runs builds a fresh one.
            self._viewport_renderer = None
            self._viewport_records = None
            self._viewport_failed_snapshot = None
            self._viewport_export_snapshot = None
            self._viewport_needs_update = True
            renderer = None
        elif renderer is not None and renderer.take_needs_full_export():
            self._viewport_records = None
            self._viewport_failed_snapshot = None
            self._viewport_snapshot = None
            self._viewport_export_snapshot = None
            self._viewport_needs_update = True
        if getattr(self, "_viewport_needs_update", False) and not _is_render_active():
            # Never export from here: view_draw runs where Blender forbids
            # writing datablocks (no FUNC_ALLOW_WRITE), which a linked-
            # Tangent bake does.  tag_update() has Blender call view_update
            # in its writable context; with no records it exports in full.
            # Throttled like _RedrawPump's re-tag (each redraw lands here).
            now = time.monotonic()
            if now - getattr(self, "_viewport_last_tag_update", 0.0) >= 0.25:
                self._viewport_last_tag_update = now
                self.tag_update()
        if renderer is None:
            err = getattr(self, "_viewport_error", None)
            if err:
                self.update_stats("", f"RISE Viewport error: {err}")
            return

        region = context.region
        rv3d = context.region_data
        if region is None or rv3d is None or region.width <= 0 or region.height <= 0:
            return

        camera, rect = exporter.viewport_render_view(region, rv3d, context.space_data, depsgraph)
        renderer.request(camera, self._viewport_camera_key(camera))

        frame = renderer.latest_frame()
        error = renderer.error or getattr(self, "_viewport_error", None)
        if error:
            self.update_stats("", f"RISE Viewport error: {error}")
        if frame is None:
            return
        if not error:
            state = "polished" if frame.polished else "1 spp"
            busy = "  \u00b7  waiting for render" if _is_render_active() else ""
            self.update_stats("", f"RISE Viewport  \u00b7  {frame.image.width} x {frame.image.height}  \u00b7  {state}{busy}")

        import gpu

        if getattr(self, "_viewport_texture_serial", None) != frame.serial:
            image = frame.image
            buf = gpu.types.Buffer("FLOAT", image.width * image.height * 4, image.rgba)
            self._viewport_texture = gpu.types.GPUTexture((image.width, image.height), format="RGBA16F", data=buf)
            self._viewport_texture_serial = frame.serial

        self.bind_display_space_shader(depsgraph.scene)
        try:
            _draw_texture_top_down(self._viewport_texture, rect)
        finally:
            self.unbind_display_space_shader()


class _PendingSceneExport:
    """One `.RISEscene` export waiting for the render pass that carries it.

    The operator (ui.RISE_OT_export_risescene) arms it, then calls
    ``bpy.ops.render.render(layer=...)``; ``render()`` for THAT view layer
    takes it and writes the file instead of rendering.  It stays armed until
    the operator disarms it, and while it is armed every other final-render
    ``render()`` (material previews never take or skip it)
    call returns at once: under ``blender -b`` Blender ignores ``layer=`` and
    calls ``render()`` once per enabled view layer, and none of those may
    become a real final render.  Single-slot: exports run one at a time on
    the main thread.
    """

    _armed = None
    _lock = threading.Lock()

    def __init__(self, path: str, layer: str | None = None):
        self.path = path
        self.layer = layer
        self.out_path = None
        self.warnings: list[str] = []
        self.error: str | None = None
        self.ran = False
        self.skipped_passes = 0

    @classmethod
    def arm(cls, path: str, layer: str | None = None) -> "_PendingSceneExport":
        with cls._lock:
            cls._armed = cls(path, layer)
            return cls._armed

    @classmethod
    def claim(cls, depsgraph):
        """For a final render(): ``(pending, skip)``.  ``pending`` is the
        export to run in this pass (its layer, not yet run); ``skip`` is True
        for any other pass while an export is armed."""
        with cls._lock:
            pending = cls._armed
            if pending is None:
                return None, False
            layer = getattr(getattr(depsgraph, "view_layer", None), "name", None)
            if not pending.ran and (pending.layer is None or layer == pending.layer):
                pending.ran = True
                return pending, False
            pending.skipped_passes += 1
            return None, True

    @classmethod
    def disarm(cls):
        with cls._lock:
            cls._armed = None

    def run(self, depsgraph, bridge_path, camera_override=None):
        self.ran = True  # (claim() already set it)
        try:
            with _EXPORT_LOCK:
                scene_data, render_settings = exporter.export_scene(depsgraph, camera_override=camera_override)
            warnings = list(scene_data.warnings)
            needing_bake = [mat.name for mat in material_bake.materials_needing_bake(depsgraph.scene, depsgraph=depsgraph)]
            if needing_bake:
                warnings.append("Materials a render would ask you to bake first (exported with their direct translation): "
                                + ", ".join(needing_bake))
            warnings.extend(bridge.export_scene(scene_data, render_settings, self.path, bridge_path=bridge_path))
            self.warnings = warnings
            self.out_path = self.path
        except Exception as exc:
            self.error = str(exc)


def request_scene_export(path: str, layer: str | None = None) -> _PendingSceneExport:
    return _PendingSceneExport.arm(path, layer)


def cancel_scene_export() -> None:
    _PendingSceneExport.disarm()


def _render_settings_fingerprint(scene):
    """Everything ``build_render_settings`` reads, as a comparable value.

    A Scene datablock update says nothing about what changed, so the
    viewport compares this before deciding a scene update was transform-only.
    """
    import dataclasses
    from .blender_compat import rna_key

    # A world swap arrives as a Scene update; the world's own edits arrive
    # as World updates (a full export), but swapping to an untouched world
    # only shows here.
    world = getattr(scene, "world", None)
    world = getattr(world, "original", world)  # stable across depsgraph rebuilds
    return dataclasses.astuple(exporter.build_render_settings(scene)) + (rna_key(world) if world is not None else 0,)


_TEXTURE_BATCH = None


def _draw_texture_top_down(texture, rect):
    """Draw a texture whose rows are stored top-down (RISE's order) into
    ``rect`` = (x, y, w, h) region pixels, flipping V instead of the pixels."""
    global _TEXTURE_BATCH
    import gpu
    from gpu_extras.batch import batch_for_shader

    shader = gpu.shader.from_builtin("IMAGE")
    if _TEXTURE_BATCH is None:
        _TEXTURE_BATCH = batch_for_shader(
            shader, "TRIS",
            {
                "pos": ((0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)),
                "texCoord": ((0.0, 1.0), (1.0, 1.0), (1.0, 0.0), (0.0, 0.0)),
            },
            indices=((0, 1, 2), (2, 3, 0)),
        )
    x, y, w, h = rect
    with gpu.matrix.push_pop():
        gpu.matrix.translate((x, y))
        gpu.matrix.scale((w, h))
        shader.uniform_sampler("image", texture)
        _TEXTURE_BATCH.draw(shader)


def _engine_state(engine) -> dict:
    """An engine's Python-side attributes, read without touching RNA.

    Once Blender frees the engine (RE_engine_free) the struct is invalidated
    and ordinary attribute access raises ReferenceError -- while the Python
    object can live on (a traceback holding it), so __del__ and the redraw
    pump still need to reach the viewport worker.
    """
    return object.__getattribute__(engine, "__dict__")


class _RedrawPump:
    """Main-thread bridge from viewport workers to ``tag_redraw()``.

    Worker threads must not call into bpy, so they raise a flag that this
    ``bpy.app.timers`` callback checks every ``INTERVAL`` seconds while any
    viewport engine is alive.  It also re-runs a ``view_update`` that was
    deferred while a final render was active, so the viewport refreshes
    when that render ends instead of on the next mouse move.  An engine
    Blender has freed (its struct invalidated) has its worker stopped here.
    """

    INTERVAL = 0.05
    _engines = None

    @classmethod
    def add(cls, engine):
        import weakref

        if cls._engines is None:
            cls._engines = weakref.WeakSet()
        cls._engines.add(engine)
        timers = getattr(getattr(bpy, "app", None), "timers", None)
        # Blender keys timers on the function object, so this must be the
        # one module-level function (a bound classmethod is a new object on
        # every access and would register a fresh timer each time).
        if timers is not None and not timers.is_registered(_redraw_pump_tick):
            timers.register(_redraw_pump_tick, first_interval=cls.INTERVAL, persistent=True)

    @classmethod
    def tick(cls):
        engines = list(cls._engines or ())
        render_active = _is_render_active()
        for engine in engines:
            try:
                state = _engine_state(engine)
            except Exception:
                continue
            renderer = state.get("_viewport_renderer")
            if renderer is not None:
                try:
                    engine.is_preview  # any RNA read: raises once Blender freed the engine
                except ReferenceError:
                    try:
                        RISEBlenderRenderEngine._stop_viewport_renderer(engine)
                    except Exception:
                        pass
                    cls._engines.discard(engine)
                    continue
                except Exception:
                    pass
            wants = renderer.take_redraw() if renderer is not None else False
            needs_update = state.get("_viewport_needs_update", False) and not render_active
            if not wants and not needs_update:
                continue
            try:
                if needs_update:
                    # Blender runs view_update (writable context) for the
                    # deferred export -- but only for a viewport on an active
                    # screen, so re-tag at most once a second, not every tick.
                    now = time.monotonic()
                    if now - state.get("_viewport_last_tag_update", 0.0) >= 1.0:
                        engine._viewport_last_tag_update = now
                        engine.tag_update()
                engine.tag_redraw()
            except ReferenceError:
                # Freed by Blender but kept alive (e.g. by a traceback):
                # nothing will ever draw it again, so release its worker.
                try:
                    RISEBlenderRenderEngine._stop_viewport_renderer(engine)
                except Exception:
                    pass
                cls._engines.discard(engine)
            except Exception:
                continue
        return cls.INTERVAL if cls._engines else None

    @classmethod
    def stop_all(cls, join_timeout: float = 30.0):
        """Stop every viewport worker and wait for it (add-on unregister)."""
        timers = getattr(getattr(bpy, "app", None), "timers", None)
        if timers is not None and timers.is_registered(_redraw_pump_tick):
            timers.unregister(_redraw_pump_tick)
        for engine in list(cls._engines or ()):
            try:
                RISEBlenderRenderEngine._stop_viewport_renderer(engine)
            except Exception:
                continue
        cls._engines = None
        return viewport.stop_all_renderers(join_timeout=join_timeout)


def _redraw_pump_tick():
    return _RedrawPump.tick()

def register():
    bpy.utils.register_class(RISEBlenderRenderEngine)


def _native_render_running() -> bool:
    """A final render, material preview or .RISEscene export is in (or may
    yet enter) the native bridge: a render() call or a render worker."""
    with _ACTIVE_RENDERS_LOCK:
        return _NATIVE_RENDER_WORKERS > 0


def unregister():
    # Close every viewport session (each worker closes its own on exit)
    # before the bridge tears down RISE's global log.
    viewports_closed = _RedrawPump.stop_all()
    if viewports_closed and not _native_render_running():
        bridge.shutdown()
    else:
        # A viewport worker or a render / preview worker is still inside a
        # native call (a large scene's build can outlast the wait): tearing
        # the bridge's globals down under it would crash.  Leave the library
        # loaded; the process exit (or a re-register) finds it intact.
        print("RISE: a render or viewport worker is still running; the native bridge is left loaded.")
    # Known limitation: unregister_class runs ED_render_engine_changed, which
    # joins running preview jobs under the GIL -- a RISE material preview
    # still rendering then cannot finish (its render() needs the GIL), and
    # Blender hangs.  Python cannot release the GIL around that call; disable
    # the add-on only with no material preview rendering.
    bpy.utils.unregister_class(RISEBlenderRenderEngine)
