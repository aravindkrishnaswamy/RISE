"""Unit tests for the ABI v28 interactive viewport: depsgraph update
classification, the transform fast-path plan, the background worker, and
ViewportSession's cross-thread close.  Runs with a bare ``python3`` (no
Blender, no bridge library):

    python3 src/Blender/addons/rise_renderer/test_viewport_v28.py
"""

import os
import sys
import threading
import time
import types
import unittest

_ADDON_DIR = os.path.dirname(os.path.abspath(__file__))


def _load_v27_stubs():
    # test_viewport_v27 installs the bpy / mathutils stubs and a bare
    # `rise_renderer` package (so __init__.py's bpy registration never runs).
    import importlib.util
    spec = importlib.util.spec_from_file_location("_rise_v27_stubs", os.path.join(_ADDON_DIR, "test_viewport_v27.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)


_load_v27_stubs()
from rise_renderer import bridge, exporter, viewport  # noqa: E402


def _update(id_type, obj_type=None, geometry=False, shading=False, transform=False):
    cls = type(id_type, (), {})
    idblock = cls()
    if obj_type is not None:
        idblock.type = obj_type
    return types.SimpleNamespace(id=idblock, is_updated_geometry=geometry,
                                 is_updated_shading=shading, is_updated_transform=transform)


class ClassifyUpdatesTest(unittest.TestCase):
    def test_selection_only_is_nothing(self):
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Object", "MESH")]), viewport.UPDATE_NONE)

    def test_transform_needs_scan(self):
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Object", "MESH", transform=True)]),
                         viewport.UPDATE_SCAN)

    def test_geometry_or_shading_is_full(self):
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Object", "MESH", geometry=True)]),
                         viewport.UPDATE_FULL)
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Object", "MESH", shading=True)]),
                         viewport.UPDATE_FULL)

    def test_camera_object_and_data_are_ignored(self):
        updates = [_update("Object", "CAMERA", transform=True, shading=True), _update("Camera")]
        self.assertEqual(viewport.classify_depsgraph_updates(updates), viewport.UPDATE_NONE)

    def test_scene_and_collection_need_scan(self):
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Scene")]), viewport.UPDATE_SCAN)
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Collection")]), viewport.UPDATE_SCAN)

    def test_other_datablocks_are_full(self):
        for id_type in ("Material", "ShaderNodeTree", "Mesh", "World", "Light", "Image"):
            self.assertEqual(viewport.classify_depsgraph_updates([_update(id_type)]), viewport.UPDATE_FULL, id_type)

    def test_full_wins_over_scan(self):
        updates = [_update("Object", "MESH", transform=True), _update("Material")]
        self.assertEqual(viewport.classify_depsgraph_updates(updates), viewport.UPDATE_FULL)


def _record(key, names, transform, updatable=True):
    return exporter.ViewportInstanceRecord(key=key, object_names=list(names), transform=list(transform),
                                           updatable=updatable)


IDENTITY = [1.0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 1.0]
MOVED = [1.0, 0, 0, 3.0, 0, 1.0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 1.0]


class PlanTransformUpdateTest(unittest.TestCase):
    def test_unchanged_is_empty(self):
        records = [_record((0, 1), ["a_m0", "a_m1"], IDENTITY)]
        self.assertEqual(exporter.plan_viewport_transform_update(records, {(0, 1): IDENTITY}), {})

    def test_moved_instance_moves_every_bucket(self):
        records = [_record((0, 1), ["a_m0", "a_m1"], IDENTITY), _record((0, 2), ["b_m0"], IDENTITY)]
        moves = exporter.plan_viewport_transform_update(records, {(0, 1): MOVED, (0, 2): IDENTITY})
        self.assertEqual(moves, {"a_m0": MOVED, "a_m1": MOVED})

    def test_non_updatable_move_needs_full(self):
        records = [_record((0, 1), [], IDENTITY, updatable=False)]
        self.assertIsNone(exporter.plan_viewport_transform_update(records, {(0, 1): MOVED}))

    def test_added_or_removed_instance_needs_full(self):
        records = [_record((0, 1), ["a"], IDENTITY)]
        self.assertIsNone(exporter.plan_viewport_transform_update(records, {(0, 1): IDENTITY, (0, 2): IDENTITY}))
        self.assertIsNone(exporter.plan_viewport_transform_update(records, {(0, 3): IDENTITY}))

    def test_duplicate_scan_key_needs_full(self):
        records = [_record((0, 1), ["a"], IDENTITY)]
        self.assertIsNone(exporter.plan_viewport_transform_update(records, {(0, 1): None}))

    def test_no_records_needs_full(self):
        self.assertIsNone(exporter.plan_viewport_transform_update([], {}))

    def test_fit_render_size(self):
        self.assertEqual(exporter._fit_render_size(1920, 1080, 960), (960, 540))
        self.assertEqual(exporter._fit_render_size(400, 300, 960), (400, 300))
        self.assertEqual(exporter._fit_render_size(0.2, 0.2, 960), (1, 1))


class FakeImage:
    def __init__(self, polished, serial):
        self.width = 4
        self.height = 2
        self.rgba = [float(serial)] * 32
        self.polished = polished


class FakeSession:
    """Records calls; can report busy or fail on demand."""

    def __init__(self, scene_data, log):
        self.scene_data = scene_data
        self.log = log
        self.closed = False
        self.busy_renders = 0
        self.fail_moves = False

    def render(self, camera_data, use_polish=False):
        if self.busy_renders > 0:
            self.busy_renders -= 1
            raise bridge.BridgeBusyError("RISE engine busy (render in progress)")
        self.log.append(("render", self.scene_data, camera_data, use_polish))
        return FakeImage(use_polish, len(self.log))

    def set_object_transforms(self, moves):
        if self.fail_moves:
            raise bridge.BridgeError("unknown object")
        self.log.append(("moves", self.scene_data, dict(moves)))

    def close(self):
        self.closed = True
        self.log.append(("close", self.scene_data))


def _wait_for(predicate, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.005)
    return False


class ViewportRendererTest(unittest.TestCase):
    def setUp(self):
        self.log = []
        self.sessions = []
        self._saved = (viewport.POLISH_DELAY_S, viewport.BUSY_RETRY_S)
        viewport.POLISH_DELAY_S = 0.05
        viewport.BUSY_RETRY_S = 0.02

        def factory(scene_data, render_settings):
            if scene_data == "refused":
                raise bridge.BridgeError("native refused the scene")
            session = FakeSession(scene_data, self.log)
            self.sessions.append(session)
            return session

        self.renderer = viewport.ViewportRenderer(session_factory=factory)

    def tearDown(self):
        self.renderer.stop(join_timeout=5.0)
        viewport.POLISH_DELAY_S, viewport.BUSY_RETRY_S = self._saved

    def renders(self):
        return [entry for entry in self.log if entry[0] == "render"]

    def test_renders_then_polishes_once_idle(self):
        self.renderer.submit_scene("s1", None)
        self.renderer.request("cam1", ("k1",))
        self.assertTrue(_wait_for(lambda: len(self.renders()) >= 2))
        first, second = self.renders()[:2]
        self.assertEqual((first[2], first[3]), ("cam1", False))
        self.assertEqual((second[2], second[3]), ("cam1", True))
        frame = self.renderer.latest_frame()
        self.assertTrue(frame.polished)
        self.assertTrue(self.renderer.take_redraw())
        time.sleep(0.15)
        self.assertEqual(len(self.renders()), 2, "a polished, unchanged view is not rendered again")

    def test_same_request_is_a_noop_and_new_camera_rerenders(self):
        self.renderer.submit_scene("s1", None)
        self.renderer.request("cam1", ("k1",))
        self.assertTrue(_wait_for(lambda: len(self.renders()) >= 2))
        self.renderer.request("cam1-again", ("k1",))
        time.sleep(0.1)
        self.assertEqual(len(self.renders()), 2)
        self.renderer.request("cam2", ("k2",))
        self.assertTrue(_wait_for(lambda: any(r[2] == "cam2" for r in self.renders())))

    def test_moves_apply_after_scene_and_trigger_rerender(self):
        self.renderer.submit_scene("s1", None)
        self.renderer.request("cam", ("k",))
        self.assertTrue(_wait_for(lambda: len(self.renders()) >= 1))
        self.renderer.submit_moves({"obj_m0": [1.0] * 16})
        self.assertTrue(_wait_for(lambda: any(e[0] == "moves" for e in self.log)))
        moves_at = next(i for i, e in enumerate(self.log) if e[0] == "moves")
        self.assertTrue(_wait_for(lambda: any(e[0] == "render" for e in self.log[moves_at + 1:])),
                        "a move re-renders the current view")

    def test_new_scene_supersedes_pending_moves_and_closes_old_session(self):
        self.renderer.submit_scene("s1", None)
        self.renderer.request("cam", ("k",))
        self.assertTrue(_wait_for(lambda: len(self.sessions) == 1))
        self.renderer.submit_moves({"obj": [0.0] * 16})
        self.renderer.submit_scene("s2", None)
        self.assertTrue(_wait_for(lambda: len(self.sessions) == 2 and self.sessions[0].closed))
        self.assertTrue(_wait_for(lambda: any(r[1] == "s2" for r in self.renders())))
        self.assertFalse(any(e[0] == "moves" and e[1] == "s2" for e in self.log),
                         "moves computed against s1 must not be applied to s2")

    def test_busy_engine_is_retried(self):
        self.renderer.submit_scene("s1", None)
        self.assertTrue(_wait_for(lambda: len(self.sessions) == 1))
        self.sessions[0].busy_renders = 3
        self.renderer.request("cam", ("k",))
        self.assertTrue(_wait_for(lambda: len(self.renders()) >= 1))
        self.assertEqual(self.sessions[0].busy_renders, 0)

    def test_failed_move_asks_for_a_full_export(self):
        self.renderer.submit_scene("s1", None)
        self.assertTrue(_wait_for(lambda: len(self.sessions) == 1))
        self.sessions[0].fail_moves = True
        self.renderer.submit_moves({"gone": [0.0] * 16})
        self.assertTrue(_wait_for(self.renderer.take_needs_full_export))

    def test_refused_scene_reports_error_and_clears_frame(self):
        self.renderer.submit_scene("refused", None)
        self.renderer.request("cam", ("k",))
        self.assertTrue(_wait_for(lambda: self.renderer.error is not None))
        self.assertIn("refused", self.renderer.error)
        self.assertIsNone(self.renderer.latest_frame())

    def test_stop_closes_the_session(self):
        self.renderer.submit_scene("s1", None)
        self.assertTrue(_wait_for(lambda: len(self.sessions) == 1))
        self.renderer.stop(join_timeout=5.0)
        self.assertFalse(self.renderer.alive)
        self.assertTrue(self.sessions[0].closed)


class ReviewRegressionTest(unittest.TestCase):
    """Round-1 review findings, each pinned."""

    def test_update_deferred_during_a_final_render_exports_in_full(self):
        from rise_renderer import engine as eng_mod
        inst = eng_mod.RISEBlenderRenderEngine()
        inst._viewport_records = [_record((0, 1), ["a"], IDENTITY)]
        with eng_mod._ACTIVE_RENDERS_LOCK:
            eng_mod._ACTIVE_RENDERS += 1
        try:
            inst.view_update(None, None)
        finally:
            with eng_mod._ACTIVE_RENDERS_LOCK:
                eng_mod._ACTIVE_RENDERS -= 1
        self.assertTrue(inst._viewport_needs_update)
        self.assertIsNone(inst._viewport_records,
                          "the retry cannot see the deferred update, so it must not plan from stale records")

    def test_camera_key_covers_depth_of_field(self):
        from rise_renderer.engine import RISEBlenderRenderEngine
        base = exporter.CameraData(
            projection_type=0, location=(0, 0, 0), forward=(0, 1, 0), up=(0, 0, 1),
            fov_y_radians=0.8, ortho_scale=1.0, width=4, height=4, pixel_aspect=1.0,
            shift_x=0.0, shift_y=0.0,
        )
        import dataclasses
        dof = dataclasses.replace(base, use_dof=1, fstop=2.8, focus_distance=3.0)
        self.assertNotEqual(RISEBlenderRenderEngine._viewport_camera_key(base),
                            RISEBlenderRenderEngine._viewport_camera_key(dof))


class WorkerReviewRegressionTest(ViewportRendererTest):
    def test_busy_moves_are_dropped_when_a_newer_scene_arrives(self):
        self.renderer.submit_scene("s1", None)
        self.assertTrue(_wait_for(lambda: len(self.sessions) == 1))
        gate = threading.Event()
        original = FakeSession.set_object_transforms
        owner = self

        def busy_once(session, moves):
            if not gate.is_set():
                gate.set()
                # The main thread submits a newer export while this move is in flight.
                owner.renderer.submit_scene("s2", None)
                raise bridge.BridgeBusyError("RISE engine busy (render in progress)")
            return original(session, moves)

        FakeSession.set_object_transforms = busy_once
        try:
            self.renderer.submit_moves({"obj": [9.0] * 16})
            self.assertTrue(_wait_for(lambda: len(self.sessions) == 2))
            time.sleep(0.15)
            self.assertFalse(any(e[0] == "moves" for e in self.log),
                             "moves planned against s1 must not be retried on s2")
        finally:
            FakeSession.set_object_transforms = original

    def test_failed_build_is_reported_for_a_full_export(self):
        self.renderer.submit_scene("refused", None)
        self.assertTrue(_wait_for(lambda: self.renderer.build_failed))
        self.renderer.submit_scene("s1", None)
        # Not just "the flag cleared" (submit_scene clears it at once): the
        # good scene must actually have been built, and the flag stay clear.
        self.assertTrue(_wait_for(lambda: len(self.sessions) == 1))
        self.assertFalse(self.renderer.build_failed)


class RedrawPumpTimerTest(unittest.TestCase):
    def test_timer_registers_once(self):
        import sys as _sys
        from rise_renderer import engine as eng_mod
        registered = []

        class Timers:
            def is_registered(self, fn):
                return fn in registered

            def register(self, fn, **kwargs):
                registered.append(fn)

            def unregister(self, fn):
                registered.remove(fn)

        bpy = _sys.modules["bpy"]
        saved = getattr(bpy.app, "timers", None)
        bpy.app.timers = Timers()
        try:
            for _ in range(3):
                eng_mod._RedrawPump.add(eng_mod.RISEBlenderRenderEngine())
            self.assertEqual(len(registered), 1)
            eng_mod._RedrawPump.stop_all(join_timeout=1.0)
            self.assertEqual(registered, [])
        finally:
            if saved is None:
                del bpy.app.timers
            else:
                bpy.app.timers = saved


class _BlockingLibrary:
    """Stands in for the ctypes library: viewport_render blocks until released."""

    def __init__(self):
        self.entered = threading.Event()
        self.release = threading.Event()
        self.destroyed = []

    def rise_blender_viewport_render(self, session, camera, polish, result, err, size):
        self.entered.set()
        self.release.wait(5.0)
        return 0  # fail cleanly; the test only cares about lifetime

    def rise_blender_viewport_destroy(self, session):
        self.destroyed.append(session)

    def rise_blender_free_render_result(self, result):
        pass


class ViewportSessionCloseTest(unittest.TestCase):
    def _session(self, library):
        session = bridge.ViewportSession.__new__(bridge.ViewportSession)
        session._library = library
        session._session = 0xBEEF
        session._lock = threading.Lock()
        session._in_call = False
        session._close_pending = False
        return session

    def test_close_during_render_defers_destroy_to_the_end_of_the_call(self):
        library = _BlockingLibrary()
        session = self._session(library)
        camera = exporter.CameraData(
            projection_type=0, location=(0, 0, 0), forward=(0, 1, 0), up=(0, 0, 1),
            fov_y_radians=0.8, ortho_scale=1.0, width=4, height=4, pixel_aspect=1.0,
            shift_x=0.0, shift_y=0.0,
        )
        errors = []

        def worker():
            try:
                session.render(camera)
            except bridge.BridgeError as exc:
                errors.append(exc)

        thread = threading.Thread(target=worker)
        thread.start()
        self.assertTrue(library.entered.wait(5.0))
        session.close()
        self.assertEqual(library.destroyed, [], "close must not destroy under a running native call")
        self.assertTrue(session.closed)
        library.release.set()
        thread.join(5.0)
        self.assertEqual(library.destroyed, [0xBEEF], "the deferred destroy runs when the call ends")
        with self.assertRaises(bridge.BridgeError):
            session.render(camera)

    def test_close_when_idle_destroys_immediately_and_once(self):
        library = _BlockingLibrary()
        session = self._session(library)
        session.close()
        session.close()
        self.assertEqual(library.destroyed, [0xBEEF])


class FramePlaybackTest(unittest.TestCase):
    """Round-4: a frame change's ANIMATION flag (reported as shading) must
    not force a full re-export of every animated object."""

    def test_shading_only_object_on_a_frame_change_is_a_scan(self):
        update = _update("Object", "MESH", shading=True, transform=True)
        self.assertEqual(viewport.classify_depsgraph_updates([update], frame_changed=True), viewport.UPDATE_SCAN)
        self.assertEqual(viewport.classify_depsgraph_updates([update]), viewport.UPDATE_FULL,
                         "without a frame change a shading update is a real edit")

    def test_action_update_on_a_frame_change_is_ignored(self):
        updates = [_update("Object", "MESH", shading=True, transform=True), _update("Action")]
        self.assertEqual(viewport.classify_depsgraph_updates(updates, frame_changed=True), viewport.UPDATE_SCAN)
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Action")]), viewport.UPDATE_FULL,
                         "an Action edit outside playback stays a full update")

    def test_geometry_and_non_geometry_objects_stay_full(self):
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Object", "MESH", geometry=True)], frame_changed=True),
                         viewport.UPDATE_FULL)
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Object", "LIGHT", shading=True)], frame_changed=True),
                         viewport.UPDATE_FULL)

    def test_shading_fingerprint_change_forces_full(self):
        old = (((0, 1), IDENTITY, ("fp", 1)),)
        moved = list(IDENTITY)
        moved[3] = 1.0
        self.assertFalse(exporter.viewport_shading_changed(old, (((0, 1), moved, ("fp", 1)),)),
                         "a pure move keeps the fingerprint")
        self.assertTrue(exporter.viewport_shading_changed(old, (((0, 1), moved, ("fp", 2)),)),
                        "an animated object colour (fingerprint) changed")
        self.assertTrue(exporter.viewport_shading_changed(None, old))
        self.assertTrue(exporter.viewport_shading_changed(old, old + old), "the instance set changed")

    def test_fingerprint_reads_object_info_visibility_and_slots(self):
        material = types.SimpleNamespace(as_pointer=lambda: 7)
        obj = types.SimpleNamespace(color=(1, 0, 0, 1), pass_index=2, hide_render=False, visible_camera=True,
                                    material_slots=[types.SimpleNamespace(link="OBJECT", material=material)])
        base = exporter._object_shading_fingerprint(obj)
        obj.pass_index = 3
        self.assertNotEqual(exporter._object_shading_fingerprint(obj), base)
        obj.pass_index = 2
        obj.visible_camera = False
        self.assertNotEqual(exporter._object_shading_fingerprint(obj), base)
        obj.visible_camera = True
        obj.material_slots = []
        self.assertNotEqual(exporter._object_shading_fingerprint(obj), base)


class UnrenderedDataTest(unittest.TestCase):
    """Round-10: data the exporter never reads triggers no export."""

    def test_compositor_tree_and_annotations_are_ignored(self):
        comp = _update("CompositorNodeTree")
        comp.id.bl_idname = "CompositorNodeTree"
        self.assertEqual(viewport.classify_depsgraph_updates([comp]), viewport.UPDATE_NONE)
        self.assertEqual(viewport.classify_depsgraph_updates([_update("FreestyleLineStyle")]), viewport.UPDATE_NONE)
        # A Grease Pencil object counts in full only with a Geometry Nodes
        # modifier (which can instance meshes the export renders).  Without
        # one it is a SCAN, not nothing: removing / applying that modifier
        # tags only the GP object, and the snapshot must see the instances
        # it generated disappear.
        gp = _update("Object", "GREASEPENCIL", geometry=True)
        gp.id.modifiers = []
        self.assertEqual(viewport.classify_depsgraph_updates([gp]), viewport.UPDATE_SCAN)
        untagged = _update("Object", "GREASEPENCIL")
        untagged.id.modifiers = []
        self.assertEqual(viewport.classify_depsgraph_updates([untagged]), viewport.UPDATE_NONE)
        # With the last snapshot's instancers known, only a GP object that WAS
        # one scans (its modifier just went); drawing on a plain one is nothing.
        gp.id.modifiers = []
        gp.id.as_pointer = lambda: 0xabc
        self.assertEqual(viewport.classify_depsgraph_updates([gp], instancers=frozenset({0xabc})), viewport.UPDATE_SCAN)
        self.assertEqual(viewport.classify_depsgraph_updates([gp], instancers=frozenset({0xdef})), viewport.UPDATE_NONE)
        self.assertEqual(viewport.classify_depsgraph_updates([gp], instancers=frozenset()), viewport.UPDATE_NONE)
        # Lazy: a callable is asked once, and only for a Grease Pencil update.
        calls = []
        lazy = lambda: calls.append(1) or frozenset({0xabc})
        self.assertEqual(viewport.classify_depsgraph_updates([gp, gp], instancers=lazy), viewport.UPDATE_SCAN)
        self.assertEqual(len(calls), 1)
        self.assertEqual(viewport.classify_depsgraph_updates([_update("Object", "MESH")], instancers=lazy), viewport.UPDATE_NONE)
        self.assertEqual(len(calls), 1, "no Grease Pencil update, no instancer set")
        # A Geometry Nodes modifier with its viewport display off evaluates to
        # nothing: the object is plain strokes.
        gp.id.modifiers = [types.SimpleNamespace(type="NODES", show_viewport=False)]
        self.assertEqual(viewport.classify_depsgraph_updates([gp], instancers=frozenset()), viewport.UPDATE_NONE)
        gp.id.modifiers = [types.SimpleNamespace(type="NODES", show_viewport=True)]
        self.assertEqual(viewport.classify_depsgraph_updates([gp], instancers=frozenset()), viewport.UPDATE_FULL)
        gp.id.modifiers = [types.SimpleNamespace(type="NODES")]
        self.assertEqual(viewport.classify_depsgraph_updates([gp]), viewport.UPDATE_FULL)
        moved = _update("Object", "GREASEPENCIL", transform=True)
        moved.id.modifiers = [types.SimpleNamespace(type="NODES")]
        self.assertEqual(viewport.classify_depsgraph_updates([moved]), viewport.UPDATE_SCAN)

    def test_shader_and_geometry_node_trees_stay_full(self):
        for idname in ("ShaderNodeTree", "GeometryNodeTree"):
            tree = _update(idname)
            tree.id.bl_idname = idname
            self.assertEqual(viewport.classify_depsgraph_updates([tree]), viewport.UPDATE_FULL, idname)


class ViewportInvisibleTest(unittest.TestCase):
    """Round-5: what the material-preview viewport cannot show (delta lights,
    animated non-rendered drivers) triggers no export."""

    def _light_object(self, kind, **flags):
        update = _update("Object", "LIGHT", **flags)
        update.id.data = types.SimpleNamespace(type=kind)
        return update

    def test_delta_light_object_and_data_updates_are_scans(self):
        # The snapshot then decides: nothing for an untracked point light,
        # a full export when an area light (tracked) turned into one.
        self.assertEqual(viewport.classify_depsgraph_updates([self._light_object("POINT", shading=True)]), viewport.UPDATE_SCAN)
        self.assertEqual(viewport.classify_depsgraph_updates([self._light_object("SUN", geometry=True)]), viewport.UPDATE_SCAN)
        point = _update("PointLight")
        point.id.type = "POINT"
        self.assertEqual(viewport.classify_depsgraph_updates([point]), viewport.UPDATE_SCAN)

    def test_delta_lights_are_not_tracked(self):
        light = lambda kind: types.SimpleNamespace(type="LIGHT", data=types.SimpleNamespace(type=kind))
        self.assertFalse(exporter._viewport_tracks(light("POINT")))
        self.assertFalse(exporter._viewport_tracks(light("SUN")))
        self.assertTrue(exporter._viewport_tracks(light("AREA")))
        self.assertTrue(exporter._viewport_tracks(types.SimpleNamespace(type="MESH")))

    def test_area_light_stays_full(self):
        self.assertEqual(viewport.classify_depsgraph_updates([self._light_object("AREA", shading=True)]), viewport.UPDATE_FULL)
        area = _update("AreaLight")
        area.id.type = "AREA"
        self.assertEqual(viewport.classify_depsgraph_updates([area]), viewport.UPDATE_FULL)

    def test_animated_empty_on_a_frame_change_is_a_scan(self):
        empty = _update("Object", "EMPTY", shading=True, transform=True)
        self.assertEqual(viewport.classify_depsgraph_updates([empty], frame_changed=True), viewport.UPDATE_SCAN)
        self.assertEqual(viewport.classify_depsgraph_updates([empty]), viewport.UPDATE_FULL)

    def test_posed_armature_on_a_frame_change_is_a_scan(self):
        # Pose evaluation sets the armature's GEOMETRY flag too.
        rig = _update("Object", "ARMATURE", geometry=True, shading=True, transform=True)
        self.assertEqual(viewport.classify_depsgraph_updates([rig], frame_changed=True), viewport.UPDATE_SCAN)
        self.assertEqual(viewport.classify_depsgraph_updates([rig]), viewport.UPDATE_FULL)


class SnapshotInstancersTest(unittest.TestCase):
    def test_instancers_are_the_parents_of_instance_keys(self):
        snapshot = (((0, 0x10), IDENTITY, ("fp",)),
                    ((1, 0x20, (1, 0, 0), 0x30), IDENTITY, ("fp",)),
                    ((1, 0x40, (2, 0, 0), 0x40), IDENTITY, ("fp",)))
        self.assertEqual(exporter.viewport_snapshot_instancers(snapshot), frozenset({0x20, 0x40}))
        self.assertIsNone(exporter.viewport_snapshot_instancers(None))
        self.assertEqual(exporter.viewport_snapshot_instancers(()), frozenset())


class HairFileModeSeparationTest(unittest.TestCase):
    """A viewport build and an F12 render of the same CURVES object stage
    different .hair files, so neither reads or overwrites the other's groom."""

    def test_viewport_and_render_paths_differ(self):
        obj = types.SimpleNamespace(name_full="Hair Groom", as_pointer=lambda: 0x1234)
        viewport_path = exporter._hair_file_path("/staging", obj, "VIEWPORT")
        render_path = exporter._hair_file_path("/staging", obj, "RENDER")
        self.assertNotEqual(viewport_path, render_path)
        self.assertTrue(viewport_path.endswith("_vp.hair"), viewport_path)
        self.assertTrue(render_path.endswith(".hair") and not render_path.endswith("_vp.hair"), render_path)
        self.assertEqual(os.path.dirname(viewport_path), os.path.dirname(render_path))


class PreviewNotCountedTest(unittest.TestCase):
    """Round-8: a material preview does not count as an active render, so
    viewport edits made while one runs are not deferred into full exports."""

    def _render_and_peek(self, is_preview):
        from rise_renderer import engine as eng_mod
        inst = eng_mod.RISEBlenderRenderEngine()
        inst.is_preview = is_preview
        seen = []
        inst._render = lambda depsgraph: seen.append((eng_mod._is_render_active(), eng_mod._native_render_running()))
        inst.render(None)
        return seen[0], (eng_mod._is_render_active(), eng_mod._native_render_running())

    def test_preview_is_not_counted(self):
        (during, native_during), (after, native_after) = self._render_and_peek(True)
        self.assertFalse(during)
        self.assertFalse(after)
        # ...but it IS inside the native bridge's reach: unregister() must
        # not shut the bridge down under it.
        self.assertTrue(native_during)
        self.assertFalse(native_after)

    def test_final_render_is_counted(self):
        (during, native_during), (after, native_after) = self._render_and_peek(False)
        self.assertTrue(during)
        self.assertFalse(after)
        self.assertTrue(native_during)
        self.assertFalse(native_after)


class FailedExportSkipTest(unittest.TestCase):
    """Round-4: a failed export is not re-run on every selection click, but
    a real change, or a deferred update the retry cannot see, still is."""

    def setUp(self):
        from rise_renderer import engine as eng_mod
        self.eng = eng_mod
        self.saved = (exporter.scan_viewport_instance_snapshot, eng_mod._render_settings_fingerprint)
        self.snap = {"value": (((0, 1), IDENTITY, ("fp",)),)}
        exporter.scan_viewport_instance_snapshot = lambda depsgraph: self.snap["value"]
        eng_mod._render_settings_fingerprint = lambda scene: "fp"
        self.inst = eng_mod.RISEBlenderRenderEngine()
        self.inst.tag_update = lambda: None
        self.inst._viewport_renderer = types.SimpleNamespace(build_failed=True)
        self.inst._viewport_records = [_record((0, 1), ["a"], IDENTITY)]
        self.inst._viewport_snapshot = self.snap["value"]
        self.inst._viewport_export_snapshot = self.snap["value"]  # the submitted export's
        self.inst._viewport_settings = "fp"
        self.graph = types.SimpleNamespace(updates=[_update("Scene")], scene=None)

    def tearDown(self):
        exporter.scan_viewport_instance_snapshot, self.eng._render_settings_fingerprint = self.saved

    def test_native_refusal_is_not_retried_on_a_click(self):
        self.assertIsNone(self.inst._plan_viewport_update(self.graph))

    def test_a_real_change_retries(self):
        moved = list(IDENTITY)
        moved[3] = 1.0
        self.snap["value"] = (((0, 1), moved, ("fp",)),)
        self.assertEqual(self.inst._plan_viewport_update(self.graph), "full")
        self.assertEqual(self.inst._plan_viewport_update(
            types.SimpleNamespace(updates=[_update("Material")], scene=None)), "full")

    def test_moves_planned_during_a_failed_build_do_not_hide_the_failure(self):
        # A move advanced the live snapshot while the build that later failed
        # was running; the failure is judged against the SUBMITTED state, so
        # the (unchanged-since-move) scene is retried, not skipped.
        moved = list(IDENTITY)
        moved[3] = 1.0
        self.snap["value"] = (((0, 1), moved, ("fp",)),)
        self.inst._viewport_snapshot = self.snap["value"]
        self.assertEqual(self.inst._plan_viewport_update(self.graph), "full")

    def test_a_new_worker_never_skips_its_first_export(self):
        self.inst._viewport_failed_snapshot = self.snap["value"]
        self.inst._viewport_renderer = types.SimpleNamespace(alive=False)
        self.inst.tag_update = lambda: None
        self.inst.view_draw(types.SimpleNamespace(region=None, region_data=None, space_data=None), None)
        self.assertIsNone(self.inst._viewport_failed_snapshot)
        self.assertIsNone(self.inst._viewport_export_snapshot)

    def test_a_deferred_update_is_never_skipped(self):
        self.inst._defer_viewport_update()
        self.assertEqual(self.inst._plan_viewport_update(types.SimpleNamespace(updates=[], scene=None)), "full")


class Round3ReviewRegressionTest(unittest.TestCase):
    """Round-3 review findings, each pinned."""

    def _engine(self):
        from rise_renderer import engine as eng_mod
        inst = eng_mod.RISEBlenderRenderEngine()
        inst.tagged = []
        inst.tag_update = lambda: inst.tagged.append("update")
        inst.tag_redraw = lambda: inst.tagged.append("redraw")
        return eng_mod, inst

    def test_view_update_defers_while_another_export_holds_the_lock(self):
        eng_mod, inst = self._engine()
        inst._viewport_records = [_record((0, 1), ["a"], IDENTITY)]
        self.assertTrue(eng_mod._EXPORT_LOCK.acquire(blocking=False))
        try:
            inst.view_update(None, None)
        finally:
            eng_mod._EXPORT_LOCK.release()
        self.assertTrue(inst._viewport_needs_update)
        self.assertIsNone(inst._viewport_records)

    def test_view_draw_asks_blender_for_view_update_instead_of_exporting(self):
        eng_mod, inst = self._engine()
        inst._viewport_needs_update = True

        def no_export(*args, **kwargs):
            raise AssertionError("view_draw must not export (Blender forbids datablock writes there)")

        inst.view_update = no_export
        inst.view_draw(types.SimpleNamespace(region=None, region_data=None, space_data=None), None)
        self.assertIn("update", inst.tagged)

    def test_view_draw_drops_a_dead_worker(self):
        eng_mod, inst = self._engine()
        inst._viewport_renderer = types.SimpleNamespace(alive=False)
        inst._viewport_records = [_record((0, 1), ["a"], IDENTITY)]
        inst.view_draw(types.SimpleNamespace(region=None, region_data=None, space_data=None), None)
        self.assertIsNone(inst._viewport_renderer)
        self.assertIsNone(inst._viewport_records)
        self.assertIn("update", inst.tagged)

    def test_unchanged_snapshot_is_nothing_even_when_keys_collide(self):
        eng_mod, inst = self._engine()
        snapshot = (((0, 1), IDENTITY), ((0, 1), IDENTITY))  # a duplicated key: no fast path
        saved = (exporter.scan_viewport_instance_snapshot, eng_mod._render_settings_fingerprint)
        current = {"snap": snapshot}
        exporter.scan_viewport_instance_snapshot = lambda depsgraph: current["snap"]
        eng_mod._render_settings_fingerprint = lambda scene: "fp"
        try:
            inst._viewport_records = []
            inst._viewport_renderer = types.SimpleNamespace(build_failed=False)
            inst._viewport_settings = "fp"
            inst._viewport_snapshot = snapshot
            depsgraph = types.SimpleNamespace(updates=[_update("Scene")], scene=None)
            self.assertIsNone(inst._plan_viewport_update(depsgraph), "a selection click moved nothing")
            moved = list(IDENTITY)
            moved[3] = 2.0
            current["snap"] = (((0, 1), IDENTITY), ((0, 1), moved))
            self.assertEqual(inst._plan_viewport_update(depsgraph), "full", "a colliding instance moved")
        finally:
            exporter.scan_viewport_instance_snapshot, eng_mod._render_settings_fingerprint = saved

    def test_stop_all_renderers_shares_one_deadline_and_reports_stragglers(self):
        release = threading.Event()

        def slow_factory(scene_data, render_settings):
            release.wait(10.0)
            return FakeSession(scene_data, [])

        renderers = [viewport.ViewportRenderer(session_factory=slow_factory) for _ in range(3)]
        for r in renderers:
            r.submit_scene("s", None)
        time.sleep(0.1)
        start = time.monotonic()
        stopped = viewport.stop_all_renderers(join_timeout=0.3)
        elapsed = time.monotonic() - start
        self.assertFalse(stopped, "workers inside a native build are reported as still running")
        self.assertLess(elapsed, 0.9, "one shared deadline, not 0.3 s per worker")
        release.set()
        self.assertTrue(viewport.stop_all_renderers(join_timeout=5.0))

    def test_export_reuses_one_render_slot(self):
        from rise_renderer import ui

        class Slot:
            def __init__(self, name):
                self.name = name

        class Slots(list):
            def new(self, name):
                self.append(Slot(name))
                return self[-1]

        slots = Slots([Slot("Slot 1"), Slot("Slot 2")])
        first = ui._export_render_slot(slots)
        second = ui._export_render_slot(slots)
        self.assertEqual(first, 2)
        self.assertEqual(second, 2)
        self.assertEqual(len(slots), 3)
        # The user picked the export slot and rendered into it: the next
        # export must not overwrite that render.
        third = ui._export_render_slot(slots, active_index=2)
        self.assertNotEqual(third, 2)
        self.assertEqual(len(slots), 4)
        # A real render went into a "RISE export" slot (recorded by identity,
        # _track_real_render_slot): that slot is never reused, even after
        # other slots are removed and the indices shift.
        saved = set(ui._REAL_RENDER_SLOTS)
        try:
            ui._REAL_RENDER_SLOTS.add(ui._slot_key(slots[2]))
            fourth = ui._export_render_slot(slots, active_index=0)
            self.assertNotEqual(fourth, 2)
            self.assertEqual(fourth, 3, "the other, unused export slot is reused")
            del slots[0]  # a slot removed: indices shift, identities do not
            fifth = ui._export_render_slot(slots, active_index=0)
            self.assertEqual(slots[fifth].name, "RISE export")
            self.assertNotEqual(ui._slot_key(slots[fifth]), ui._slot_key(slots[1]), "the rendered-into slot stays protected")
        finally:
            ui._REAL_RENDER_SLOTS.clear()
            ui._REAL_RENDER_SLOTS.update(saved)

    def test_a_rendered_export_slot_is_renamed_out_of_reuse(self):
        from rise_renderer import ui

        class Slot:
            def __init__(self, name):
                self.name = name

        slots = [Slot("Slot 1"), Slot("RISE export")]
        saved = ui._render_result_slots
        ui._render_result_slots = lambda: slots
        try:
            ui._rename_rendered_export_slot(ui._slot_key(slots[1]))
        finally:
            ui._render_result_slots = saved
        self.assertEqual(slots[1].name, "Slot 2", "the name, which survives undo and reloads, is the mark")

    def test_the_render_thread_only_queues_the_rename(self):
        from rise_renderer import ui

        class Slot:
            def __init__(self, name):
                self.name = name

        class Slots(list):
            active_index = 1

        slots = Slots([Slot("Slot 1"), Slot("RISE export")])
        saved = (ui._render_result_slots, set(ui._REAL_RENDER_SLOTS))
        ui._render_result_slots = lambda: slots
        try:
            ui._track_real_render_slot(None)  # what render_pre runs (on the job thread)
            self.assertEqual(slots[1].name, "RISE export", "the handler renames nothing itself")
            self.assertIn(ui._slot_key(slots[1]), ui._REAL_RENDER_SLOTS)
            self.assertEqual(ui._PENDING_SLOT_RENAMES, [ui._slot_key(slots[1])], "...it only queues the rename")
            self.assertEqual(ui._drain_slot_renames(), 0.5)
            self.assertEqual(slots[1].name, "Slot 2", "the main-thread timer renames it")
            self.assertEqual(ui._PENDING_SLOT_RENAMES, [])
        finally:
            ui._render_result_slots = saved[0]
            ui._REAL_RENDER_SLOTS.clear()
            ui._REAL_RENDER_SLOTS.update(saved[1])
            ui._PENDING_SLOT_RENAMES.clear()


if __name__ == "__main__":
    unittest.main()
