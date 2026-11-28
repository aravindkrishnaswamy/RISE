"""Unit tests for ABI v25 camera export (Fisheye + shifted non-DOF perspective)."""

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
    elif not hasattr(sys.modules["bpy"], "context"):
        sys.modules["bpy"].context = types.SimpleNamespace(
            scene=types.SimpleNamespace(unit_settings=types.SimpleNamespace(scale_length=1.0))
        )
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

    def __getitem__(self, idx):
        return (self.x, self.y, self.z)[idx]


class _FakeMatrix:
    def __init__(self):
        self.translation = _Vec3(0, -5, 0)
        self.col = [_Vec3(1, 0, 0), _Vec3(0, 0, 1), _Vec3(0, -1, 0), _Vec3(0, -5, 0)]


def _make_camera_obj(cam_type="PERSP", **extra):
    data = types.SimpleNamespace(
        type=cam_type,
        lens=50.0,
        sensor_width=36.0,
        sensor_height=24.0,
        sensor_fit="AUTO",
        shift_x=0.0,
        shift_y=0.0,
        ortho_scale=6.0,
        angle_y=0.78539816,
        clip_start=0.1,
        dof=types.SimpleNamespace(
            use_dof=False,
            aperture_fstop=2.8,
            focus_distance=5.0,
            aperture_blades=0,
            aperture_rotation=0.0,
            aperture_ratio=1.0,
            focus_object=None,
        ),
        view_frame=lambda scene=None: [
            _Vec3(-0.36, 0.24, -1.0),
            _Vec3(0.36, 0.24, -1.0),
            _Vec3(0.36, -0.24, -1.0),
            _Vec3(-0.36, -0.24, -1.0),
        ],
    )
    for k, v in extra.items():
        setattr(data, k, v)
    return types.SimpleNamespace(name="Cam", data=data, matrix_world=_FakeMatrix())


class TestCameraV25(unittest.TestCase):
    def _rs(self):
        return types.SimpleNamespace(width=640, height=480, pixel_aspect=1.0)

    def test_pano_fisheye_exports_projection_type_2(self):
        state = exporter._ExportState()
        cam_obj = _make_camera_obj(
            "PANO", panorama_type="FISHEYE_EQUISOLID", fisheye_fov=math.radians(150.0)
        )
        cd = exporter._camera_payload(cam_obj, self._rs(), state)
        self.assertEqual(cd.projection_type, 2)
        self.assertAlmostEqual(cd.fov_y_radians, math.radians(150.0), places=5)
        self.assertEqual(state.warnings, [])

    def test_pano_fisheye_over_180_warns_and_clamps(self):
        state = exporter._ExportState()
        cam_obj = _make_camera_obj(
            "PANO", panorama_type="FISHEYE_EQUIDISTANT", fisheye_fov=math.radians(220.0)
        )
        cd = exporter._camera_payload(cam_obj, self._rs(), state)
        self.assertEqual(cd.projection_type, 2)
        self.assertAlmostEqual(cd.fov_y_radians, math.pi, places=5)
        self.assertTrue(any("180 deg" in w for w in state.warnings))

    def test_pano_equirectangular_warns_and_falls_back_to_perspective(self):
        state = exporter._ExportState()
        cam_obj = _make_camera_obj("PANO", panorama_type="EQUIRECTANGULAR")
        cd = exporter._camera_payload(cam_obj, self._rs(), state)
        self.assertEqual(cd.projection_type, 0)
        self.assertTrue(any("EQUIRECTANGULAR" in w for w in state.warnings))


if __name__ == "__main__":
    unittest.main()
