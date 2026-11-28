"""Unit tests for ABI v24 material translations:
  - ShaderNodeBsdfDiffuse with Roughness -> MATERIAL_OREN_NAYAR_EON
  - ShaderNodeBsdfTranslucent (standalone & in MixShader) -> MATERIAL_DIFFUSE_TRANSMISSION
  - ShaderNodeBsdfGlass (rough uncolored vs smooth/tinted) -> MATERIAL_ROUGH_DIELECTRIC / MATERIAL_DIELECTRIC
"""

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

from rise_renderer import exporter, material_bake  # noqa: E402


class _FakeLink:
    def __init__(self, from_node, from_socket=None, is_muted=False):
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


def _make_material(name, root_node):
    out_node = _FakeNode(
        "ShaderNodeOutputMaterial",
        "Material Output",
        inputs=[_FakeSocket("Surface", "SHADER"), _FakeSocket("Volume", "SHADER")],
        is_active_output=True,
        target="ALL",
    )
    out_node.inputs[0].links.append(_FakeLink(root_node))
    tree = types.SimpleNamespace(nodes=[root_node, out_node])
    return types.SimpleNamespace(
        name=name,
        name_full=name,
        use_nodes=True,
        node_tree=tree,
        use_backface_culling=False,
        pass_index=0,
        diffuse_color=(0.8, 0.8, 0.8, 1.0),
    )


class TestPbrMaterialsV24(unittest.TestCase):
    def test_diffuse_bsdf_roughness_routes_to_oren_nayar_eon(self):
        diff = _FakeNode(
            "ShaderNodeBsdfDiffuse",
            "Diffuse BSDF",
            inputs=[
                _FakeSocket("Color", "RGBA", (0.7, 0.4, 0.2, 1.0)),
                _FakeSocket("Roughness", "VALUE", 0.65),
                _FakeSocket("Normal", "VECTOR", (0.0, 0.0, 0.0)),
            ],
        )
        mat = _make_material("ClayMat", diff)
        self.assertEqual(material_bake.classify_material(mat), "simple")

        state = exporter._ExportState()
        leaf = material_bake.MixLeafSpec(kind="diffuse", node=diff, factors=())
        mat_name, _mod, _gen, _attrs = exporter._export_simple_bsdf_leaf(
            mat, leaf, state, label_prefix="ClayMat"
        )
        self.assertIsNotNone(mat_name)
        exported = [m for m in state.materials if m.name == mat_name][0]
        self.assertEqual(exported.model, exporter.MATERIAL_OREN_NAYAR_EON)
        self.assertAlmostEqual(float(exported.roughness_painter_name), 0.65, places=4)
        self.assertEqual(state.warnings, [])

    def test_diffuse_bsdf_zero_roughness_stays_lambert(self):
        diff = _FakeNode(
            "ShaderNodeBsdfDiffuse",
            "Diffuse BSDF",
            inputs=[
                _FakeSocket("Color", "RGBA", (0.5, 0.5, 0.5, 1.0)),
                _FakeSocket("Roughness", "VALUE", 0.0),
                _FakeSocket("Normal", "VECTOR", (0.0, 0.0, 0.0)),
            ],
        )
        mat = _make_material("FlatMat", diff)
        state = exporter._ExportState()
        leaf = material_bake.MixLeafSpec(kind="diffuse", node=diff, factors=())
        mat_name, _mod, _gen, _attrs = exporter._export_simple_bsdf_leaf(
            mat, leaf, state, label_prefix="FlatMat"
        )
        exported = [m for m in state.materials if m.name == mat_name][0]
        self.assertEqual(exported.model, exporter.MATERIAL_LAMBERT)

    def test_translucent_bsdf_standalone_and_in_mix_shader(self):
        trans = _FakeNode(
            "ShaderNodeBsdfTranslucent",
            "Translucent BSDF",
            inputs=[
                _FakeSocket("Color", "RGBA", (0.2, 0.8, 0.2, 1.0)),
                _FakeSocket("Normal", "VECTOR", (0.0, 0.0, 0.0)),
            ],
        )
        mat_standalone = _make_material("LeafTrans", trans)
        self.assertEqual(material_bake.classify_material(mat_standalone), "simple")

        state = exporter._ExportState()
        leaf = material_bake.MixLeafSpec(kind="translucent", node=trans, factors=())
        mat_name, _mod, _gen, _attrs = exporter._export_simple_bsdf_leaf(
            mat_standalone, leaf, state, label_prefix="LeafTrans"
        )
        exported = [m for m in state.materials if m.name == mat_name][0]
        self.assertEqual(exported.model, exporter.MATERIAL_DIFFUSE_TRANSMISSION)
        self.assertEqual(exported.diffuse_painter_name, "none")
        self.assertIsNotNone(exported.tau_painter_name)

        # Also verify inside a MixShader(Diffuse, Translucent)
        diff = _FakeNode(
            "ShaderNodeBsdfDiffuse",
            "Diffuse BSDF",
            inputs=[
                _FakeSocket("Color", "RGBA", (0.2, 0.6, 0.2, 1.0)),
                _FakeSocket("Roughness", "VALUE", 0.0),
                _FakeSocket("Normal", "VECTOR", (0.0, 0.0, 0.0)),
            ],
        )
        mix = _FakeNode(
            "ShaderNodeMixShader",
            "Mix Shader",
            inputs=[
                _FakeSocket("Fac", "VALUE", 0.35),
                _FakeSocket("Shader", "SHADER"),
                _FakeSocket("Shader", "SHADER"),
            ],
        )
        mix.inputs[1].links.append(_FakeLink(diff))
        mix.inputs[2].links.append(_FakeLink(trans))
        mat_mix = _make_material("LeafMix", mix)
        self.assertEqual(material_bake.classify_material(mat_mix), "simple")
        leaves = material_bake.flatten_mix_shader_surface(mat_mix.node_tree.nodes[1])
        self.assertIsNotNone(leaves)
        self.assertEqual([l.kind for l in leaves], ["diffuse", "translucent"])

    def test_glass_bsdf_routes_rough_white_to_rough_dielectric_and_tinted_to_dielectric(self):
        rough_glass = _FakeNode(
            "ShaderNodeBsdfGlass",
            "Glass BSDF",
            inputs=[
                _FakeSocket("Color", "RGBA", (1.0, 1.0, 1.0, 1.0)),
                _FakeSocket("Roughness", "VALUE", 0.4),
                _FakeSocket("IOR", "VALUE", 1.5),
                _FakeSocket("Normal", "VECTOR", (0.0, 0.0, 0.0)),
            ],
        )
        mat_rough = _make_material("FrostedGlass", rough_glass)
        self.assertEqual(material_bake.classify_material(mat_rough), "simple")

        state = exporter._ExportState()
        leaf = material_bake.MixLeafSpec(kind="glass", node=rough_glass, factors=())
        mat_name, _mod, _gen, _attrs = exporter._export_simple_bsdf_leaf(
            mat_rough, leaf, state, label_prefix="FrostedGlass"
        )
        exported = [m for m in state.materials if m.name == mat_name][0]
        self.assertEqual(exported.model, exporter.MATERIAL_ROUGH_DIELECTRIC)
        self.assertAlmostEqual(float(exported.alpha_x_painter_name), 0.16, places=4)
        self.assertAlmostEqual(float(exported.ior_painter_name), 1.5, places=4)

        tinted_glass = _FakeNode(
            "ShaderNodeBsdfGlass",
            "Glass BSDF",
            inputs=[
                _FakeSocket("Color", "RGBA", (0.2, 0.9, 0.4, 1.0)),
                _FakeSocket("Roughness", "VALUE", 0.3),
                _FakeSocket("IOR", "VALUE", 1.5),
                _FakeSocket("Normal", "VECTOR", (0.0, 0.0, 0.0)),
            ],
        )
        mat_tinted = _make_material("EmeraldGlass", tinted_glass)
        state2 = exporter._ExportState()
        leaf2 = material_bake.MixLeafSpec(kind="glass", node=tinted_glass, factors=())
        mat_name2, _, _, _ = exporter._export_simple_bsdf_leaf(
            mat_tinted, leaf2, state2, label_prefix="EmeraldGlass"
        )
        exported2 = [m for m in state2.materials if m.name == mat_name2][0]
        self.assertEqual(exported2.model, exporter.MATERIAL_DIELECTRIC)

        sharp_glass = _FakeNode(
            "ShaderNodeBsdfGlass",
            "Glass BSDF",
            inputs=[
                _FakeSocket("Color", "RGBA", (1.0, 1.0, 1.0, 1.0)),
                _FakeSocket("Roughness", "VALUE", 0.5),
                _FakeSocket("IOR", "VALUE", 1.5),
                _FakeSocket("Normal", "VECTOR", (0.0, 0.0, 0.0)),
            ],
            distribution="SHARP",
        )
        mat_sharp = _make_material("SharpGlass", sharp_glass)
        state3 = exporter._ExportState()
        leaf3 = material_bake.MixLeafSpec(kind="glass", node=sharp_glass, factors=())
        mat_name3, _, _, _ = exporter._export_simple_bsdf_leaf(
            mat_sharp, leaf3, state3, label_prefix="SharpGlass"
        )
        exported3 = [m for m in state3.materials if m.name == mat_name3][0]
        self.assertEqual(exported3.model, exporter.MATERIAL_DIELECTRIC)
        self.assertGreaterEqual(float(exported3.scatter_painter_name), 1.0e5)


if __name__ == "__main__":
    unittest.main()
