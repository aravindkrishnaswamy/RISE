"""Unit tests for ABI v26 AOV pass mask and channel-generic region flipping."""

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

from rise_renderer import bridge  # noqa: E402
from rise_renderer.engine import RISEBlenderRenderEngine, compute_aov_mask  # noqa: E402


class TestAovV26(unittest.TestCase):
    def test_compute_aov_mask(self):
        self.assertEqual(compute_aov_mask(None), 0)
        vl = types.SimpleNamespace(
            use_pass_z=True, use_pass_normal=False, use_pass_diffuse_color=True
        )
        self.assertEqual(compute_aov_mask(vl), bridge.AOV_DEPTH | bridge.AOV_ALBEDO)

    def test_extract_flipped_region_channels_1ch_and_3ch(self):
        # 2x2 top-down 1-channel depth: row0=[1, 2], row1=[3, 4]
        # bottom-up should be: row0=[3, 4], row1=[1, 2]
        out1 = list(
            RISEBlenderRenderEngine._extract_flipped_region_channels(
                [1.0, 2.0, 3.0, 4.0], 2, 2, 1, 0, 0, 2, 2
            )
        )
        self.assertEqual(out1, [3.0, 4.0, 1.0, 2.0])

        # 2x2 top-down 3-channel RGB, crop right column (x=1, w=1, h=2)
        rgb = [
            1.0, 0.0, 0.0,   2.0, 0.0, 0.0,
            3.0, 0.0, 0.0,   4.0, 0.0, 0.0,
        ]
        out3 = list(
            RISEBlenderRenderEngine._extract_flipped_region_channels(
                rgb, 2, 2, 3, 1, 0, 1, 2
            )
        )
        self.assertEqual(out3, [4.0, 0.0, 0.0, 2.0, 0.0, 0.0])


if __name__ == "__main__":
    unittest.main()
