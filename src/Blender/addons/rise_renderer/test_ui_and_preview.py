"""Unit tests for UI SMS panel gating and preview-mode render overrides."""

import os
import sys
import types
import unittest

_ADDON_DIR = os.path.dirname(os.path.abspath(__file__))
_PKG_NAME = "rise_renderer"


def _install_stubs():
    if "bpy" not in sys.modules:
        bpy_mod = types.ModuleType("bpy")
        bpy_mod.app = types.SimpleNamespace(version=(5, 3, 0), tempdir="/tmp")
        bpy_mod.types = types.SimpleNamespace(
            RenderEngine=type("RenderEngine", (), {}),
            AddonPreferences=type("AddonPreferences", (), {}),
            PropertyGroup=type("PropertyGroup", (), {}),
            Panel=type("Panel", (), {}),
            Operator=type("Operator", (), {}),
            Scene=type("Scene", (), {}),
            Camera=type("Camera", (), {}),
        )
        bpy_mod.props = types.SimpleNamespace(
            StringProperty=lambda **kw: None,
            IntProperty=lambda **kw: None,
            FloatProperty=lambda **kw: None,
            BoolProperty=lambda **kw: None,
            EnumProperty=lambda **kw: None,
            PointerProperty=lambda **kw: None,
        )
        bpy_mod.utils = types.SimpleNamespace(
            register_class=lambda cls: None,
            unregister_class=lambda cls: None,
        )
        sys.modules["bpy"] = bpy_mod
    else:
        # Ensure Panel and Operator exist if another test installed minimal stubs first.
        if not hasattr(sys.modules["bpy"].types, "Panel"):
            sys.modules["bpy"].types.Panel = type("Panel", (), {})
        if not hasattr(sys.modules["bpy"].types, "Operator"):
            sys.modules["bpy"].types.Operator = type("Operator", (), {})
        if not hasattr(sys.modules["bpy"].types, "Camera"):
            sys.modules["bpy"].types.Camera = type("Camera", (), {})
    if "bpy_extras" not in sys.modules:
        be = types.ModuleType("bpy_extras")
        nsu = types.ModuleType("bpy_extras.node_shader_utils")
        nsu.PrincipledBSDFWrapper = type("PrincipledBSDFWrapper", (), {})
        be.node_shader_utils = nsu
        sys.modules["bpy_extras"] = be
        sys.modules["bpy_extras.node_shader_utils"] = nsu
    if "mathutils" not in sys.modules:
        mu = types.ModuleType("mathutils")
        mu.Vector = lambda v: tuple(v)
        sys.modules["mathutils"] = mu
    if _PKG_NAME not in sys.modules:
        pkg = types.ModuleType(_PKG_NAME)
        pkg.__path__ = [_ADDON_DIR]
        sys.modules[_PKG_NAME] = pkg


_install_stubs()

from rise_renderer.engine import apply_preview_overrides  # noqa: E402
from rise_renderer.ui import sms_panel_enabled  # noqa: E402


class TestSmsPanelGating(unittest.TestCase):
    def test_enabled_only_for_pt_pel_and_pt_spectral(self):
        self.assertTrue(sms_panel_enabled("1"))
        self.assertTrue(sms_panel_enabled("2"))
        self.assertTrue(sms_panel_enabled(1))
        self.assertTrue(sms_panel_enabled(2))
        for disabled in ("0", "3", "4", "5", "6", "7", "8", "9", "10"):
            with self.subTest(rasterizer_type=disabled):
                self.assertFalse(sms_panel_enabled(disabled))


class TestPreviewOverrides(unittest.TestCase):
    def _make_settings(self, **overrides):
        defaults = dict(
            pixel_samples=256,
            max_recursion=12,
            rasterizer_kind=9,
            use_path_tracing=False,
            sms_enabled=True,
            adaptive_max_samples=1024,
            path_guiding_enabled=True,
            progressive_enabled=True,
            oidn_denoise=True,
            oidn_quality=1,
            oidn_prefilter=1,
        )
        defaults.update(overrides)
        return types.SimpleNamespace(**defaults)

    def test_caps_expensive_settings_and_switches_auto_to_pt_pel(self):
        rs = self._make_settings()
        apply_preview_overrides(rs)
        self.assertEqual(rs.pixel_samples, 16)
        self.assertEqual(rs.max_recursion, 4)
        self.assertEqual(rs.rasterizer_kind, 1)
        self.assertTrue(rs.use_path_tracing)
        self.assertFalse(rs.sms_enabled)
        self.assertEqual(rs.adaptive_max_samples, 0)
        self.assertFalse(rs.path_guiding_enabled)
        self.assertFalse(rs.progressive_enabled)
        self.assertEqual(rs.oidn_quality, 3)
        self.assertEqual(rs.oidn_prefilter, 0)

    def test_preserves_lower_user_budgets_and_pt_spectral(self):
        rs = self._make_settings(
            pixel_samples=4,
            max_recursion=2,
            rasterizer_kind=2,
            oidn_denoise=False,
            oidn_quality=1,
            oidn_prefilter=1,
        )
        apply_preview_overrides(rs)
        self.assertEqual(rs.pixel_samples, 4)
        self.assertEqual(rs.max_recursion, 2)
        self.assertEqual(rs.rasterizer_kind, 2)
        self.assertEqual(rs.oidn_quality, 1)
        self.assertEqual(rs.oidn_prefilter, 1)


class TestExportOperatorRefusals(unittest.TestCase):
    """The .RISEscene export refuses -- arming nothing and touching no render
    setting -- while a job that would share or join its render pass runs."""

    def setUp(self):
        import rise_renderer.engine as engine_module
        import rise_renderer.ui as ui_module
        self.engine_module = engine_module
        self.ui_module = ui_module
        self.bpy = sys.modules["bpy"]
        self.saved_app_attr = getattr(self.bpy.app, "is_job_running", None)
        self.saved_data = getattr(self.bpy, "data", None)
        self.saved_ops = getattr(self.bpy, "ops", None)
        self.saved_request = engine_module.request_scene_export
        self.saved_cancel = engine_module.cancel_scene_export
        self.armed = []
        self.renders = []
        engine_module.request_scene_export = lambda path, layer=None: self._arm(path, layer)
        engine_module.cancel_scene_export = lambda: None
        self.bpy.data = types.SimpleNamespace(images=[])
        self.bpy.ops = types.SimpleNamespace(render=types.SimpleNamespace(
            render=lambda **kw: self.renders.append(kw)))

    def tearDown(self):
        if self.saved_app_attr is None:
            if hasattr(self.bpy.app, "is_job_running"):
                delattr(self.bpy.app, "is_job_running")
        else:
            self.bpy.app.is_job_running = self.saved_app_attr
        for name, saved in (("data", self.saved_data), ("ops", self.saved_ops)):
            if saved is None:
                if hasattr(self.bpy, name):
                    delattr(self.bpy, name)
            else:
                setattr(self.bpy, name, saved)
        self.engine_module.request_scene_export = self.saved_request
        self.engine_module.cancel_scene_export = self.saved_cancel

    def _arm(self, path, layer):
        self.armed.append((path, layer))
        return types.SimpleNamespace(ran=False, error=None, warnings=[], out_path=path)

    def _run(self, running_jobs, engine):
        self.bpy.app.is_job_running = lambda job: job in running_jobs
        render = types.SimpleNamespace(engine=engine, use_compositing=True,
                                       use_sequencer=True, use_freestyle=False)
        layer = types.SimpleNamespace(name="ViewLayer", use=True)
        context = types.SimpleNamespace(
            scene=types.SimpleNamespace(render=render, view_layers=[layer]),
            view_layer=layer)
        reports = []
        op = self.ui_module.RISE_OT_export_risescene.__new__(self.ui_module.RISE_OT_export_risescene)
        op.filepath = os.path.join(os.path.sep, "nonexistent_rise_dir", "out.RISEscene")
        op.report = lambda kind, message: reports.append((tuple(kind), message))
        result = op.execute(context)
        return result, reports, render

    def _assert_refused(self, running_jobs, engine, needle):
        result, reports, render = self._run(running_jobs, engine)
        self.assertEqual(result, {"CANCELLED"})
        self.assertEqual(self.armed, [], "a refused export arms nothing")
        self.assertEqual(self.renders, [], "a refused export starts no render pass")
        self.assertEqual((render.engine, render.use_compositing, render.use_sequencer),
                         (engine, True, True), "a refused export changes no render setting")
        self.assertTrue(any(needle in message for _, message in reports), reports)

    def test_refuses_while_a_render_runs(self):
        self._assert_refused({"RENDER"}, "RISE_RENDER", "running render")

    def test_refuses_while_a_bake_runs(self):
        self._assert_refused({"OBJECT_BAKE"}, "CYCLES", "running bake")

    def test_refuses_previews_when_the_engine_must_switch(self):
        self._assert_refused({"RENDER_PREVIEW"}, "CYCLES", "material previews")

    def test_refuses_while_a_compositor_job_runs(self):
        self._assert_refused({"COMPOSITE"}, "RISE_RENDER", "compositor job")

    def test_previews_do_not_block_when_the_engine_is_already_rise(self):
        # Control: no engine switch, so no preview join -- the export proceeds.
        result, reports, render = self._run({"RENDER_PREVIEW"}, "RISE_RENDER")
        self.assertEqual(len(self.armed), 1, "the export is armed")
        self.assertEqual(self.renders, [{"layer": "ViewLayer"}], "one render pass, for the layer")
        self.assertEqual((render.engine, render.use_compositing, render.use_sequencer),
                         ("RISE_RENDER", True, True), "the pass's setting changes are restored")
        # The stub pass never runs the export, so the operator reports that.
        self.assertEqual(result, {"CANCELLED"})
        self.assertTrue(any("did not run the render pass" in m for _, m in reports), reports)


class TestBakeOperatorPreviewGuard(unittest.TestCase):
    """Bake Procedural Materials switches the engine to Cycles, which joins
    running preview jobs under the GIL: it refuses while previews render."""

    def setUp(self):
        import rise_renderer.ui as ui_module
        import rise_renderer.material_bake as material_bake
        self.ui_module = ui_module
        self.material_bake = material_bake
        self.bpy = sys.modules["bpy"]
        self.saved_job = getattr(self.bpy.app, "is_job_running", None)
        self.saved_bake = material_bake.bake_complex_materials_in_scene
        self.bakes = []
        material_bake.bake_complex_materials_in_scene = lambda scene, **kw: self.bakes.append(scene.render.engine) or 0

    def tearDown(self):
        if self.saved_job is None:
            if hasattr(self.bpy.app, "is_job_running"):
                delattr(self.bpy.app, "is_job_running")
        else:
            self.bpy.app.is_job_running = self.saved_job
        self.material_bake.bake_complex_materials_in_scene = self.saved_bake

    def _run(self, engine, previews, running=()):
        self.bpy.app.is_job_running = lambda job: (previews and job == "RENDER_PREVIEW") or job in running
        scene = types.SimpleNamespace(render=types.SimpleNamespace(engine=engine))
        op = self.ui_module.RISE_OT_bake_materials.__new__(self.ui_module.RISE_OT_bake_materials)
        op.bake_resolution, op.only_unbaked = 64, False
        reports = []
        op.report = lambda kind, message: reports.append(message)
        return op.execute(types.SimpleNamespace(scene=scene)), scene, reports

    def test_refuses_while_previews_render_and_the_engine_must_switch(self):
        result, scene, reports = self._run("RISE_RENDER", True)
        self.assertEqual(result, {"CANCELLED"})
        self.assertEqual(self.bakes, [], "nothing is baked")
        self.assertEqual(scene.render.engine, "RISE_RENDER", "the engine is untouched")
        self.assertTrue(any("material previews" in m for m in reports), reports)

    def test_bakes_through_cycles_and_restores_the_engine(self):
        result, scene, _ = self._run("RISE_RENDER", False)
        self.assertNotEqual(result, {"CANCELLED"})
        self.assertEqual(self.bakes, ["CYCLES"])
        self.assertEqual(scene.render.engine, "RISE_RENDER")

    def test_refuses_while_a_job_using_the_scene_render_runs(self):
        # The bake renders through the scene's own Render, which these use.
        for job, needle in (("RENDER", "running render"), ("OBJECT_BAKE", "running bake"),
                            ("COMPOSITE", "running compositor job")):
            with self.subTest(job=job):
                self.bakes.clear()
                result, scene, reports = self._run("CYCLES", False, running={job})
                self.assertEqual(result, {"CANCELLED"})
                self.assertEqual(self.bakes, [], "nothing is baked")
                self.assertEqual(scene.render.engine, "CYCLES")
                self.assertTrue(any(needle in m for m in reports), reports)

    def test_an_unknown_job_type_reads_as_not_running(self):
        # bpy.app.is_job_running raises TypeError for a name a Blender
        # version does not know: the operators must not fail on it.
        def strict(job):
            if job == "COMPOSITE":
                raise TypeError("is_job_running: 'COMPOSITE' not found")
            return False
        self.bpy.app.is_job_running = strict
        self.assertFalse(self.ui_module._job_running("COMPOSITE"))
        self.assertFalse(self.ui_module._job_running("RENDER"))

    def test_already_cycles_needs_no_switch_so_previews_do_not_block(self):
        result, scene, _ = self._run("CYCLES", True)
        self.assertNotEqual(result, {"CANCELLED"})
        self.assertEqual(self.bakes, ["CYCLES"])


class TestUnregisterKeepsTheBridgeUnderARender(unittest.TestCase):
    """unregister() must not shut the native bridge down while a render or
    material preview (counted apart from final renders) is inside it."""

    def setUp(self):
        import rise_renderer.engine as engine_module
        self.engine_module = engine_module
        self.saved = (engine_module._RedrawPump.stop_all, engine_module.bridge.shutdown,
                      engine_module.bpy.utils.unregister_class)
        self.shutdowns = []
        engine_module._RedrawPump.stop_all = classmethod(lambda cls, join_timeout=30.0: True)
        engine_module.bridge.shutdown = lambda: self.shutdowns.append(True)
        engine_module.bpy.utils.unregister_class = lambda cls: None

    def tearDown(self):
        stop_all, shutdown, unregister_class = self.saved
        self.engine_module._RedrawPump.stop_all = stop_all
        self.engine_module.bridge.shutdown = shutdown
        self.engine_module.bpy.utils.unregister_class = unregister_class
        self.engine_module._NATIVE_RENDER_WORKERS = 0

    def test_a_running_preview_keeps_the_bridge_loaded(self):
        self.engine_module._NATIVE_RENDER_WORKERS = 1
        self.engine_module.unregister()
        self.assertEqual(self.shutdowns, [])

    def test_idle_unregister_shuts_the_bridge_down(self):
        self.engine_module._NATIVE_RENDER_WORKERS = 0
        self.engine_module.unregister()
        self.assertEqual(self.shutdowns, [True])


if __name__ == "__main__":
    unittest.main()
