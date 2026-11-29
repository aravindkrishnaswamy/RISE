"""Unit tests for native procedural compilation of Checker, Wave, and Magic textures."""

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

from rise_renderer import material_bake, procedural_expr  # noqa: E402


class _FakeLink:
    def __init__(self, from_node, from_socket, is_muted=False):
        self.from_node = from_node
        self.from_socket = from_socket
        self.is_muted = is_muted


class _FakeSocket:
    def __init__(self, name, sock_type="VALUE", default_value=0.0):
        self.name = name
        self.type = sock_type
        self.default_value = default_value
        self.links = []

    @property
    def is_linked(self):
        return bool(self.links)


class _FakeSocketCollection(list):
    def __contains__(self, key):
        if isinstance(key, str):
            return any(s.name == key for s in self)
        return super().__contains__(key)

    def get(self, name, default=None):
        for s in self:
            if s.name == name:
                return s
        return default

    def __getitem__(self, key):
        if isinstance(key, str):
            for s in self:
                if s.name == key:
                    return s
            raise KeyError(key)
        return super().__getitem__(key)


class _FakeNode:
    def __init__(self, bl_idname, name, inputs=None, outputs=None, **extra):
        self.bl_idname = bl_idname
        self.name = name
        self.mute = False
        self.inputs = _FakeSocketCollection(inputs or [])
        self.outputs = _FakeSocketCollection(outputs or [])
        for k, v in extra.items():
            setattr(self, k, v)


def _wire_to_principled(tex_node, out_name="Color"):
    out_sock = _FakeSocket(out_name, "RGBA" if out_name == "Color" else "VALUE")
    tex_node.outputs.append(out_sock)
    base_in = _FakeSocket("Base Color", "RGBA", (0.8, 0.8, 0.8, 1.0))
    base_in.links.append(_FakeLink(tex_node, out_sock))
    principled = _FakeNode("ShaderNodeBsdfPrincipled", "Principled BSDF", inputs=[base_in])
    mat_out = _FakeNode(
        "ShaderNodeOutputMaterial",
        "Material Output",
        inputs=[_FakeSocket("Surface", "SHADER"), _FakeSocket("Volume", "SHADER")],
        is_active_output=True,
        target="ALL",
    )
    mat_out.inputs[0].links.append(_FakeLink(principled, _FakeSocket("BSDF", "SHADER")))
    tree = types.SimpleNamespace(nodes=[tex_node, principled, mat_out])
    mat = types.SimpleNamespace(name="M", name_full="M", use_nodes=True, node_tree=tree)
    return mat, base_in


class TestCheckerWaveMagic(unittest.TestCase):
    def test_checker_compiles_natively_and_classifies_simple(self):
        node = _FakeNode(
            "ShaderNodeTexChecker",
            "Checker Texture",
            inputs=[
                _FakeSocket("Vector", "VECTOR", (0.0, 0.0, 0.0)),
                _FakeSocket("Color1", "RGBA", (1.0, 0.0, 0.0, 1.0)),
                _FakeSocket("Color2", "RGBA", (0.0, 0.0, 1.0, 1.0)),
                _FakeSocket("Scale", "VALUE", 4.0),
            ],
        )
        mat, base_in = _wire_to_principled(node, "Color")
        self.assertEqual(material_bake.classify_material(mat), "simple")
        compiled = procedural_expr.compile_socket_expression(
            base_in, want_type="vec3", bbox_min=(0.0, 0.0, 0.0), bbox_max=(1.0, 1.0, 1.0)
        )
        self.assertIsNotNone(compiled)
        self.assertIn("floor(", compiled.expression)
        self.assertIn("mix(", compiled.expression)

    def test_wave_bands_and_rings_compile_natively(self):
        for wtype, prof in [("BANDS", "SIN"), ("BANDS", "SAW"), ("RINGS", "TRI")]:
            with self.subTest(wave_type=wtype, wave_profile=prof):
                node = _FakeNode(
                    "ShaderNodeTexWave",
                    "Wave Texture",
                    inputs=[
                        _FakeSocket("Vector", "VECTOR", (0.0, 0.0, 0.0)),
                        _FakeSocket("Scale", "VALUE", 3.0),
                        _FakeSocket("Distortion", "VALUE", 2.0),
                        _FakeSocket("Detail", "VALUE", 2.0),
                        _FakeSocket("Detail Scale", "VALUE", 1.0),
                        _FakeSocket("Detail Roughness", "VALUE", 0.5),
                        _FakeSocket("Phase Offset", "VALUE", 0.25),
                    ],
                    wave_type=wtype,
                    bands_direction="DIAGONAL",
                    rings_direction="SPHERICAL",
                    wave_profile=prof,
                )
                mat, base_in = _wire_to_principled(node, "Color")
                self.assertEqual(material_bake.classify_material(mat), "simple")
                compiled = procedural_expr.compile_socket_expression(
                    base_in, want_type="vec3", bbox_min=(0.0, 0.0, 0.0), bbox_max=(1.0, 1.0, 1.0)
                )
                self.assertIsNotNone(compiled)
                self.assertIn("osl_noise_texture(", compiled.expression)

    def test_magic_texture_compiles_natively(self):
        node = _FakeNode(
            "ShaderNodeTexMagic",
            "Magic Texture",
            inputs=[
                _FakeSocket("Vector", "VECTOR", (0.0, 0.0, 0.0)),
                _FakeSocket("Scale", "VALUE", 5.0),
                _FakeSocket("Distortion", "VALUE", 1.5),
            ],
            turbulence_depth=4,
        )
        mat, base_in = _wire_to_principled(node, "Color")
        self.assertEqual(material_bake.classify_material(mat), "simple")
        compiled = procedural_expr.compile_socket_expression(
            base_in, want_type="vec3", bbox_min=(0.0, 0.0, 0.0), bbox_max=(1.0, 1.0, 1.0)
        )
        self.assertIsNotNone(compiled)
        self.assertIn("sin(", compiled.expression)
        self.assertIn("cos(", compiled.expression)
        self.assertIn("select(", compiled.expression)
        self.assertNotIn("?", compiled.expression)


if __name__ == "__main__":
    unittest.main()
