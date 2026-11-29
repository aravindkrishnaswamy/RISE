"""Unit tests for ABI v27 interactive viewport camera export (and the
bpy / mathutils stubs test_viewport_v28.py reuses)."""

import math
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
        bpy_mod.context = types.SimpleNamespace(
            scene=types.SimpleNamespace(unit_settings=types.SimpleNamespace(scale_length=1.0))
        )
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

from rise_renderer import exporter  # noqa: E402
from rise_renderer.engine import RISEBlenderRenderEngine  # noqa: E402


class _Vec3:
    def __init__(self, x, y, z):
        self.x, self.y, self.z = float(x), float(y), float(z)

    def __neg__(self):
        return _Vec3(-self.x, -self.y, -self.z)

    def to_3d(self):
        return self

    def normalized(self):
        m = math.sqrt(self.x * self.x + self.y * self.y + self.z * self.z) or 1.0
        return _Vec3(self.x / m, self.y / m, self.z / m)


class _FakeViewMatrix:
    def __init__(self, loc=(0, -5, 0)):
        self.translation = _Vec3(*loc)
        self.col = [_Vec3(1, 0, 0), _Vec3(0, 0, 1), _Vec3(0, -1, 0), self.translation]

    def inverted(self):
        return self


class TestViewportV27(unittest.TestCase):
    def test_persp_and_ortho_viewport_camera_export(self):
        region = types.SimpleNamespace(width=800, height=600)
        space = types.SimpleNamespace(lens=50.0, clip_start=0.1)
        scene = types.SimpleNamespace(camera=None)

        rv3d_p = types.SimpleNamespace(
            view_perspective="PERSP", view_matrix=_FakeViewMatrix((1, -6, 2)), view_distance=8.0
        )
        cam_p = exporter.export_viewport_camera(region, rv3d_p, space, scene)
        self.assertEqual(cam_p.projection_type, 0)
        self.assertEqual(cam_p.location, (1.0, -6.0, 2.0))
        self.assertEqual((cam_p.width, cam_p.height), (800, 600))
        self.assertAlmostEqual(cam_p.clip_start, 0.1, places=5)

        rv3d_o = types.SimpleNamespace(
            view_perspective="ORTHO", view_matrix=_FakeViewMatrix((0, -5, 0)), view_distance=10.0
        )
        cam_o = exporter.export_viewport_camera(region, rv3d_o, space, scene)
        self.assertEqual(cam_o.projection_type, 1)
        self.assertGreater(cam_o.ortho_scale, 0.0)

        # Camera key changes when location or projection changes
        self.assertNotEqual(
            RISEBlenderRenderEngine._viewport_camera_key(cam_p),
            RISEBlenderRenderEngine._viewport_camera_key(cam_o),
        )

    def test_marshal_camera_callable_for_viewport_session(self):
        from rise_renderer import bridge
        region = types.SimpleNamespace(width=320, height=240)
        space = types.SimpleNamespace(lens=35.0, clip_start=0.05)
        scene = types.SimpleNamespace(camera=None)
        rv3d = types.SimpleNamespace(
            view_perspective="PERSP", view_matrix=_FakeViewMatrix((0, -4, 1)), view_distance=5.0
        )
        cam = exporter.export_viewport_camera(region, rv3d, space, scene)
        c_cam = bridge._SceneHandle._marshal_camera(None, cam)
        self.assertEqual(c_cam.width, 320)
        self.assertEqual(c_cam.height, 240)
        self.assertAlmostEqual(c_cam.clip_start, 0.05, places=5)

    def test_view_update_defers_while_final_render_active(self):
        from rise_renderer import engine as eng_mod
        inst = RISEBlenderRenderEngine()
        inst._viewport_needs_update = False
        with eng_mod._ACTIVE_RENDERS_LOCK:
            eng_mod._ACTIVE_RENDERS += 1
        try:
            inst.view_update(None, None)
            self.assertTrue(inst._viewport_needs_update)
        finally:
            with eng_mod._ACTIVE_RENDERS_LOCK:
                eng_mod._ACTIVE_RENDERS -= 1


if __name__ == "__main__":
    unittest.main()
