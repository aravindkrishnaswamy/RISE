"""Background worker for the interactive Rendered viewport (ABI v28).

Blender calls ``RenderEngine.view_update`` / ``view_draw`` on its main UI
thread.  Everything slow happens here instead, on one worker thread per
viewport engine, so the UI never waits on RISE:

* building a native session (``rise_blender_viewport_create``: painters,
  materials, every mesh's BVH, the TLAS),
* moving objects in place (``rise_blender_viewport_set_object_transforms``),
* rendering: a 1-spp frame as soon as the camera or scene changes, then,
  once nothing has changed for ``POLISH_DELAY_S``, a polished frame
  (4 spp + fast OIDN) for the same view.

The main thread only exports (bpy is not thread-safe), submits work and
draws the newest finished frame.  Requests are latest-wins: a newer scene
supersedes pending moves and an older scene, and only the newest camera is
rendered.  While a final F12 or material-preview render (or an export) holds the native
engine lock the worker's calls report busy; it retries every
``BUSY_RETRY_S`` and the viewport refreshes by itself once the render ends.

The worker cannot call into bpy, so it raises a flag that a main-thread
``bpy.app.timers`` callback turns into ``tag_redraw()`` (see
``_RedrawPump`` in engine.py).
"""

from __future__ import annotations

import atexit
import threading
import time
import weakref
from dataclasses import dataclass

from . import bridge
from .blender_compat import rna_key

POLISH_DELAY_S = 0.35
BUSY_RETRY_S = 0.25

# Every live worker, so add-on unregister and interpreter exit can stop and
# join them before the bridge library (and RISE's statics) go away.  A
# worker's thread holds the renderer alive while it runs.
_ALL_RENDERERS: "weakref.WeakSet[ViewportRenderer]" = weakref.WeakSet()


def stop_all_renderers(join_timeout: float = 30.0) -> bool:
    """Stop every worker, waiting at most ``join_timeout`` seconds IN ALL.

    Every worker is told to stop first, so they wind down together, then
    joined against one shared deadline.  Returns True when none is still
    running (a worker inside a long native build may outlive the wait).
    """
    renderers = list(_ALL_RENDERERS)
    for renderer in renderers:
        renderer.stop()
    deadline = time.monotonic() + join_timeout
    for renderer in renderers:
        if threading.current_thread() is renderer._thread:
            continue
        renderer._thread.join(max(0.0, deadline - time.monotonic()))
    return not any(renderer.alive for renderer in renderers if threading.current_thread() is not renderer._thread)


# At interpreter exit: a worker still inside a native build when the process
# tears down its statics would crash the quit, so wait for it (joins return
# at once for workers that already stopped, as unregister normally ensures).
atexit.register(stop_all_renderers, join_timeout=30.0)


@dataclass(frozen=True)
class ViewportFrame:
    image: bridge.RenderImage
    camera_key: tuple
    polished: bool
    serial: int


class ViewportRenderer:
    """One viewport's worker thread and native session.

    ``session_factory(scene_data, render_settings)`` builds a session; it
    defaults to ``bridge.ViewportSession`` and is injectable for tests.
    """

    def __init__(self, bridge_path: str | None = None, session_factory=None, clock=time.monotonic):
        self._bridge_path = bridge_path
        # The default factory keeps the marshalled scene in `prepared`, which
        # travels with a busy-requeued build, so a build waiting on a final
        # render does not re-marshal the whole scene every retry.
        self._session_factory = session_factory or (
            lambda scene_data, render_settings, prepared: bridge.ViewportSession(
                scene_data, render_settings, bridge_path=bridge_path, prepared=prepared
            )
        )
        self._factory_takes_cache = session_factory is None
        self._clock = clock
        self._cond = threading.Condition()
        self._stopped = False

        # Pending work (guarded by _cond).
        self._pending_scene = None          # (scene_data, render_settings, prepared)
        self._pending_moves: dict = {}      # RISE object name -> matrix
        self._scene_submissions = 0         # bumps per submit_scene; moves carry it
        self._build_failed = False
        self._request = None                # (camera_data, camera_key)
        self._busy_until = 0.0

        # Worker-owned state, published under _cond.
        self._session = None
        self._scene_serial = 0              # bumps on every applied scene / move
        self._last_change = 0.0             # clock() of the last camera / scene change
        self._rendered = None               # (scene_serial, camera_key, polished) last attempted
        self._frame: ViewportFrame | None = None
        self._frame_serial = 0
        self._error: str | None = None
        self._needs_full_export = False
        self._redraw = False

        self._thread = threading.Thread(target=self._run, name="RISE viewport", daemon=True)
        _ALL_RENDERERS.add(self)
        self._thread.start()

    # ------------------------------------------------------------------
    # Main-thread API
    # ------------------------------------------------------------------

    def submit_scene(self, scene_data, render_settings) -> None:
        """Replace the scene.  Supersedes any pending scene and moves."""
        with self._cond:
            self._pending_scene = (scene_data, render_settings, {})
            self._pending_moves = {}
            self._scene_submissions += 1
            self._needs_full_export = False
            # A new build is queued: until it reports, edits may plan against
            # its records (moves wait for it) instead of re-exporting again.
            self._build_failed = False
            self._cond.notify_all()

    def submit_moves(self, moves: dict) -> None:
        """Move RISE objects in place (name -> row-major 4x4 matrix).

        Applied after any pending scene, since the caller computes moves
        against the newest export.
        """
        if not moves:
            return
        with self._cond:
            self._pending_moves.update(moves)
            self._cond.notify_all()

    def request(self, camera_data, camera_key: tuple) -> None:
        """Ask for a frame of this view; a no-op when it is already the request."""
        with self._cond:
            if self._request is not None and self._request[1] == camera_key:
                return
            self._request = (camera_data, camera_key)
            self._last_change = self._clock()
            self._cond.notify_all()

    def latest_frame(self) -> ViewportFrame | None:
        with self._cond:
            return self._frame

    def take_redraw(self) -> bool:
        with self._cond:
            redraw, self._redraw = self._redraw, False
            return redraw

    def take_needs_full_export(self) -> bool:
        """True once after a move could not be applied (the caller re-exports)."""
        with self._cond:
            needs, self._needs_full_export = self._needs_full_export, False
            return needs

    @property
    def build_failed(self) -> bool:
        """True when the newest submitted scene could not become a session:
        moves have nothing to move, so the caller must export in full."""
        with self._cond:
            return self._build_failed

    @property
    def error(self) -> str | None:
        with self._cond:
            return self._error

    def stop(self, join_timeout: float | None = None) -> None:
        """Stop the worker; it closes the native session on its way out."""
        with self._cond:
            self._stopped = True
            self._cond.notify_all()
        if join_timeout is not None and threading.current_thread() is not self._thread:
            self._thread.join(join_timeout)

    @property
    def alive(self) -> bool:
        return self._thread.is_alive()

    # ------------------------------------------------------------------
    # Worker
    # ------------------------------------------------------------------

    def _next_work_locked(self, now: float):
        """Return the next job, or ``(None, timeout)`` to wait."""
        if self._busy_until > now:
            return None, self._busy_until - now
        if self._pending_scene is not None:
            scene = self._pending_scene
            self._pending_scene = None
            return ("scene", scene), None
        if self._session is None:
            return None, None
        if self._pending_moves:
            moves = self._pending_moves
            self._pending_moves = {}
            return ("moves", ( moves, self._scene_submissions )), None
        if self._request is None:
            return None, None
        camera_data, camera_key = self._request
        rendered = self._rendered
        if rendered is None or rendered[0] != self._scene_serial or rendered[1] != camera_key:
            return ("render", (camera_data, camera_key, False)), None
        if not rendered[2]:
            idle = now - self._last_change
            if idle >= POLISH_DELAY_S:
                return ("render", (camera_data, camera_key, True)), None
            return None, POLISH_DELAY_S - idle
        return None, None

    def _run(self):
        try:
            while True:
                with self._cond:
                    while True:
                        if self._stopped:
                            return
                        job, timeout = self._next_work_locked(self._clock())
                        if job is not None:
                            break
                        self._cond.wait(timeout)
                kind, payload = job
                try:
                    if kind == "scene":
                        self._build(*payload)
                    elif kind == "moves":
                        self._move(*payload)
                    else:
                        self._render(*payload)
                except bridge.BridgeBusyError:
                    with self._cond:
                        self._busy_until = self._clock() + BUSY_RETRY_S
                        if kind == "scene" and self._pending_scene is None:
                            self._pending_scene = payload
                        elif kind == "moves":
                            moves, generation = payload
                            # Only if no newer scene arrived meanwhile: moves
                            # planned against an older export must never be
                            # applied to a newer session.
                            if generation == self._scene_submissions:
                                moves.update(self._pending_moves)
                                self._pending_moves = moves
        finally:
            session, self._session = self._session, None
            if session is not None:
                try:
                    session.close()
                except Exception:
                    pass

    def _build(self, scene_data, render_settings, prepared):
        try:
            if self._factory_takes_cache:
                session = self._session_factory(scene_data, render_settings, prepared)
            else:
                session = self._session_factory(scene_data, render_settings)
        except bridge.BridgeBusyError:
            raise
        except Exception as exc:  # export-time data the native side refused
            with self._cond:
                old, self._session = self._session, None
                self._error = str(exc)
                self._frame = None
                # A newer scene already queued replaces this one anyway:
                # flagging it would only cost a needless extra export.
                if self._pending_scene is None:
                    self._build_failed = True
                self._redraw = True
            self._close_quietly(old)
            return
        with self._cond:
            old, self._session = self._session, session
            self._scene_serial += 1
            self._last_change = self._clock()
            self._error = None
            self._build_failed = False
        self._close_quietly(old)

    @staticmethod
    def _close_quietly(session):
        # A failing close of the replaced session must not kill the worker.
        if session is None:
            return
        try:
            session.close()
        except Exception:
            pass

    def _move(self, moves, generation):
        session = self._session
        try:
            session.set_object_transforms(moves)
        except bridge.BridgeBusyError:
            raise
        except Exception:
            # The session no longer matches the caller's records (or the
            # native side refused the matrices): only a re-export is correct
            # -- unless a newer scene has been submitted since, which is one.
            with self._cond:
                if generation == self._scene_submissions:
                    self._needs_full_export = True
                self._redraw = True
            return
        with self._cond:
            self._scene_serial += 1
            self._last_change = self._clock()

    def _render(self, camera_data, camera_key, polished):
        session = self._session
        with self._cond:
            serial = self._scene_serial
        try:
            image = session.render(camera_data, use_polish=polished)
        except bridge.BridgeBusyError:
            raise
        except Exception as exc:
            with self._cond:
                # Remember the attempt so a failing view is not retried in a loop.
                self._rendered = (serial, camera_key, True)
                self._error = str(exc)
                self._redraw = True
            return
        with self._cond:
            self._rendered = (serial, camera_key, polished)
            self._error = None
            if image.width > 0 and image.height > 0:
                self._frame_serial += 1
                self._frame = ViewportFrame(image=image, camera_key=camera_key,
                                            polished=polished, serial=self._frame_serial)
            self._redraw = True


# ----------------------------------------------------------------------
# Depsgraph update classification (bpy-free: reads attributes only)
# ----------------------------------------------------------------------

UPDATE_NONE = "none"   # nothing the viewport renders changed (e.g. selection)
UPDATE_SCAN = "scan"   # only transforms / scene settings may have changed
UPDATE_FULL = "full"   # data changed: re-export

# ID types whose changes never alter the Rendered viewport's scene: camera
# data is re-read from the view on every draw, and the rest are data the
# exporter never reads (the view-layer depsgraph carries the compositor's
# node group, Freestyle line styles, sequencer / audio data and annotations
# too -- after Cycles' BlenderSync, which ignores what it does not sync).
_IGNORED_ID_TYPES = {"Camera", "FreestyleLineStyle", "Mask", "MovieClip", "Sound", "Speaker",
                     "Text", "GreasePencil", "GreasePencilv3", "Annotation", "Palette", "Brush"}
# Node groups: only these kinds feed what the exporter reads (a compositor
# tree does not).
_IGNORED_NODE_TREE_IDNAMES = {"CompositorNodeTree"}
# Object types RISE never renders and which can never instance anything (a
# Grease Pencil object is NOT one: its Geometry Nodes modifiers can output
# instances, which the export renders, so its updates count).
_NONRENDERED_OBJECT_TYPES = {"SPEAKER"}
# ID types that only matter through instance transforms, visibility or
# render settings, all of which the scan / settings fingerprint re-check.
_SCAN_ID_TYPES = {"Scene", "Collection"}


def _id_type_name(idblock) -> str:
    rna = getattr(idblock, "bl_rna", None)
    identifier = getattr(rna, "identifier", None)
    return identifier if isinstance(identifier, str) else type(idblock).__name__


# Object types whose shading-only update can be a frame change's ANIMATION
# flag (the exporter's shading fingerprint re-checks them).
_FRAME_SCAN_OBJECT_TYPES = {"MESH", "CURVE", "SURFACE", "FONT", "META", "CURVES"}
# ID types a frame change re-evaluates without changing anything rendered
# by themselves: an Action's effect arrives as updates of the IDs it
# animates (an Object's transform / shading, a Material, a Light, ...).
_FRAME_IGNORED_ID_TYPES = {"Action"}
# Object types RISE renders nothing for (their effect arrives through the
# objects they drive).
_FRAME_SCAN_NONRENDERED_TYPES = {"EMPTY", "ARMATURE", "LATTICE", "SPEAKER", "LIGHT_PROBE", "LIGHTPROBE"}
# The Rendered viewport draws RISE's material-preview look (albedo + AO,
# InteractiveMaterialPreviewPipeline): no scene lights and no radiance map,
# so a point / spot / sun light (a delta light, unlike an area light's
# emitting panel) changes nothing it shows.  Revisit if the viewport ever
# renders scene lighting.
_LIGHT_ID_TYPES = {"PointLight", "SpotLight", "SunLight", "AreaLight", "Light"}


def _is_delta_light(light_data) -> bool:
    kind = getattr(light_data, "type", None)
    return isinstance(kind, str) and kind in ("POINT", "SPOT", "SUN")


def _has_active_geometry_nodes(obj) -> bool:
    """A Geometry Nodes modifier the viewport depsgraph evaluates (one with
    its viewport display off produces nothing there)."""
    return any(getattr(m, "type", None) == "NODES" and getattr(m, "show_viewport", True)
               for m in (getattr(obj, "modifiers", None) or ()))


def _original_key(idblock) -> int:
    original = getattr(idblock, "original", None) or idblock
    try:
        return int(rna_key(original))
    except Exception:
        return 0


def classify_depsgraph_updates(updates, frame_changed: bool = False, instancers=None) -> str:
    """Reduce ``depsgraph.updates`` to UPDATE_NONE / UPDATE_SCAN / UPDATE_FULL.

    Mirrors Cycles' BlenderSync::sync_recalc: an Object counts only through
    its geometry / shading / transform flags (a selection change sets none
    of them), camera objects and camera data are ignored (the view is read
    per draw), Scene and Collection updates need the transform scan and
    settings check, and any other datablock (material, node tree, mesh,
    world, area light, image, ...) changes what is rendered.  A point / spot
    / sun light (object or data) is a SCAN: the viewport does not track one,
    so the snapshot decides (nothing, unless an area light became one).

    ``instancers``: the original pointers of the objects that generated
    instances at the last snapshot (exporter.viewport_snapshot_instancers),
    None when unknown, or a callable returning either (called at most once,
    and only for a Grease Pencil update).  A Grease Pencil object with no active Geometry
    Nodes modifier is a SCAN only when it was one of them (its modifier was
    just removed / applied / disabled, and the snapshot must see its
    instances go); otherwise its stroke edits are nothing.

    ``frame_changed``: the scene frame moved since the last update (playback
    or scrubbing).  Blender reports ID_RECALC_ANIMATION as a SHADING update on
    every animated object, so then a geometry object's shading-only update is
    a SCAN -- the caller must compare the snapshots' shading fingerprints
    (exporter.viewport_shading_changed) and export in full when they differ.
    """
    result = UPDATE_NONE
    resolved = []

    def _instancers():
        if not resolved:
            resolved.append(instancers() if callable(instancers) else instancers)
        return resolved[0]

    for update in updates:
        idblock = getattr(update, "id", None)
        if idblock is None:
            continue
        type_name = _id_type_name(idblock)
        if type_name == "Object":
            if getattr(idblock, "type", None) in ( {"CAMERA"} | _NONRENDERED_OBJECT_TYPES ):
                continue
            if getattr(idblock, "type", None) in ("GREASEPENCIL", "GPENCIL") and \
                    not _has_active_geometry_nodes(idblock):
                # Strokes only: renders nothing, instances nothing (only Geometry
                # Nodes can).  But removing / applying / disabling that modifier
                # (or undoing its addition) tags only this object: when it
                # generated instances at the last snapshot (or that is unknown),
                # SCAN, so the snapshot sees them disappear (and exports in full).
                # Drawing on a plain GP object scans nothing.
                known = _instancers()
                was_instancer = known is None or _original_key(idblock) in known
                if was_instancer and (getattr(update, "is_updated_geometry", False) or
                                      getattr(update, "is_updated_transform", False) or
                                      getattr(update, "is_updated_shading", False)):
                    result = UPDATE_SCAN
                continue
            if getattr(idblock, "type", None) == "LIGHT" and _is_delta_light(getattr(idblock, "data", None)):
                # Untracked (the viewport cannot show it), so the scan decides:
                # nothing to do -- unless the light used to be an AREA light,
                # whose panel then leaves the snapshot and forces a full export.
                result = UPDATE_SCAN
                continue
            if frame_changed and getattr(idblock, "type", None) in _FRAME_SCAN_NONRENDERED_TYPES:
                # An animated Empty / Armature / Lattice renders nothing
                # itself (pose evaluation also sets its GEOMETRY flag): its
                # effect reaches the objects it drives as their own transform
                # / geometry updates.
                result = UPDATE_SCAN
                continue
            if getattr(update, "is_updated_geometry", False):
                return UPDATE_FULL
            if getattr(update, "is_updated_shading", False):
                if frame_changed and getattr(idblock, "type", None) in _FRAME_SCAN_OBJECT_TYPES:
                    result = UPDATE_SCAN
                    continue
                return UPDATE_FULL
            if getattr(update, "is_updated_transform", False):
                result = UPDATE_SCAN
            continue
        if type_name in _IGNORED_ID_TYPES or ( frame_changed and type_name in _FRAME_IGNORED_ID_TYPES ):
            continue
        if getattr(idblock, "bl_idname", None) in _IGNORED_NODE_TREE_IDNAMES:
            continue
        if type_name in _LIGHT_ID_TYPES and _is_delta_light(idblock):
            # A point / spot / sun light's data (invisible in the material-
            # preview viewport): the scan decides, as for its object above.
            result = UPDATE_SCAN
            continue
        if type_name in _SCAN_ID_TYPES:
            result = UPDATE_SCAN
            continue
        return UPDATE_FULL
    return result
