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


if __name__ == "__main__":
    unittest.main()
