"""Unit tests for native v7 .RISEscene writer (and live ./bin/rise parse/render check)."""

import os
import subprocess
import sys
import tempfile
import types
import unittest

_ADDON_DIR = os.path.dirname(os.path.abspath(__file__))
_PKG_NAME = "rise_renderer"
_REPO_ROOT = os.path.abspath(os.path.join(_ADDON_DIR, "..", "..", "..", ".."))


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

from rise_renderer import exporter, scene_writer  # noqa: E402


class TestSceneWriter(unittest.TestCase):
    def test_writes_valid_v7_risescene_and_ply(self):
        cam = exporter.CameraData(
            projection_type=0,
            location=(0.0, -4.0, 0.0),
            forward=(0.0, 1.0, 0.0),
            up=(0.0, 0.0, 1.0),
            fov_y_radians=0.9,
            ortho_scale=1.0,
            width=16,
            height=16,
            pixel_aspect=1.0,
            shift_x=0.0,
            shift_y=0.0,
            clip_start=0.1,
        )
        rs = types.SimpleNamespace(rasterizer_kind=1, pixel_samples=2)
        pnt = exporter.PainterData(name="clay_col", kind=exporter.PAINTER_UNIFORM, color=(0.7, 0.3, 0.2))
        mat = exporter.MaterialData(
            name="clay_mat",
            model=exporter.MATERIAL_OREN_NAYAR_EON,
            diffuse_painter_name="clay_col",
            roughness_painter_name="0.6",
            double_sided=True,
        )
        mesh = exporter.MeshData(
            name="quad",
            vertices=[-1.0, 0.0, -1.0, 1.0, 0.0, -1.0, 1.0, 0.0, 1.0, -1.0, 0.0, 1.0],
            normals=[0.0, -1.0, 0.0] * 4,
            uvs=[0.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0, 1.0],
            vertex_indices=[0, 1, 2, 0, 2, 3],
            normal_indices=[0, 1, 2, 0, 2, 3],
            uv_indices=[0, 1, 2, 0, 2, 3],
            double_sided=True,
            use_face_normals=False,
        )
        obj = exporter.ObjectData(
            name="quad_obj",
            geometry_name="quad",
            material_name="clay_mat",
            transform=[1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
            casts_shadows=True,
            receives_shadows=True,
            visible=True,
        )
        lgt = exporter.LightData(
            name="key_light",
            type=0,
            color=(1.0, 1.0, 1.0),
            intensity=50.0,
            position=(0.0, -3.0, 2.0),
            direction=(0.0, 0.0, -1.0),
            spot_size=0.0,
            spot_blend=0.0,
        )
        sd = exporter.SceneData(
            camera=cam,
            painters=[pnt],
            modifiers=[],
            materials=[mat],
            meshes=[mesh],
            objects=[obj],
            lights=[lgt],
            mediums=[],
            world_color=(0.0, 0.0, 0.0),
            world_strength=0.0,
            use_world_ambient=False,
        )

        with tempfile.TemporaryDirectory() as tmp:
            scene_path = os.path.join(tmp, "test_export.RISEscene")
            written = scene_writer.write_risescene(sd, rs, scene_path)
            self.assertTrue(os.path.exists(written))
            with open(written, "r", encoding="utf-8") as handle:
                text = handle.read()
            self.assertTrue(text.startswith("RISE ASCII SCENE 7\n"))
            self.assertIn("orennayar_material", text)
            self.assertIn("model\t\t\tenergy_preserving", text)
            self.assertIn("plymesh_geometry", text)
            self.assertIn("near_clip", text)

            # If ./bin/rise is built locally, verify RISE parses and renders it!
            rise_bin = os.path.join(_REPO_ROOT, "bin", "rise")
            if os.path.exists(rise_bin):
                env = dict(os.environ)
                env["RISE_MEDIA_PATH"] = tmp + os.sep
                proc = subprocess.run(
                    [rise_bin, "--width", "16", "--height", "16", "--no-denoise", written],
                    input="render\nquit\n",
                    text=True,
                    capture_output=True,
                    cwd=tmp,
                    env=env,
                    timeout=30,
                )
                self.assertEqual(proc.returncode, 0, proc.stdout + "\n" + proc.stderr)
                self.assertTrue(
                    os.path.exists(os.path.join(tmp, "rendered", "test_export.png")),
                    f"expected rendered PNG; stdout={proc.stdout} stderr={proc.stderr}",
                )

    def test_ortho_pbr_png_winding_and_empty_mesh(self):
        cam = exporter.CameraData(1, (0, -4, 0), (0, 1, 0), (0, 0, 1), 0.9, 6.0, 16, 16, 1.0, 0.0, 0.0)
        rs = types.SimpleNamespace(rasterizer_kind=1, pixel_samples=1)
        p_tex = exporter.PainterData(
            name="albedo_png", kind=exporter.PAINTER_TEXTURE_PNG, path="/tmp/a.png", color_space=exporter.COLOR_SPACE_SRGB
        )
        p_em = exporter.PainterData(name="em_col", kind=exporter.PAINTER_UNIFORM, color=(1, 1, 1))
        mat = exporter.MaterialData(
            name="pbr_mat",
            model=exporter.MATERIAL_PBR_METALLIC_ROUGHNESS,
            base_color_painter_name="albedo_png",
            metallic_painter_name="0.0",
            roughness_painter_name="0.4",
            emission_painter_name="em_col",
        )
        mesh = exporter.MeshData(
            name="tri",
            vertices=[0, 0, 0, 1, 0, 0, 0, 0, 1],
            normals=[0, -1, 0] * 3,
            uvs=[],
            vertex_indices=[0, 1, 2],
            normal_indices=[0, 1, 2],
            uv_indices=[],
            double_sided=False,
            use_face_normals=False,
        )
        empty_mesh = exporter.MeshData(
            name="empty", vertices=[], normals=[], uvs=[],
            vertex_indices=[], normal_indices=[], uv_indices=[],
            double_sided=False, use_face_normals=False,
        )
        # Negative-determinant mirror transform on X must flip triangle winding
        mirror_obj = exporter.ObjectData(
            name="mirrored", geometry_name="tri", material_name="pbr_mat",
            transform=[-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
            casts_shadows=True, receives_shadows=True, visible=True,
        )
        empty_obj = exporter.ObjectData(
            name="skip_empty", geometry_name="empty", material_name="pbr_mat",
            transform=[1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
            casts_shadows=True, receives_shadows=True, visible=True,
        )
        sd = exporter.SceneData(
            camera=cam, painters=[p_tex, p_em], modifiers=[], materials=[mat],
            meshes=[mesh, empty_mesh], objects=[mirror_obj, empty_obj],
            lights=[], mediums=[], world_color=(0, 0, 0), world_strength=0.0, use_world_ambient=False,
        )
        with tempfile.TemporaryDirectory() as tmp:
            written = scene_writer.write_risescene(sd, rs, os.path.join(tmp, "ortho.RISEscene"))
            with open(written, "r", encoding="utf-8") as handle:
                text = handle.read()
            self.assertIn("viewport_scale", text)
            self.assertIn("color_space\t\tsRGB", text)
            self.assertIn("emissive\t\tem_col", text)
            self.assertNotIn("skip_empty", text)
            ply_path = os.path.join(tmp, "ortho_meshes", "mirrored_geom_0.ply")
            with open(ply_path, "r", encoding="utf-8") as handle:
                ply_text = handle.read()
            self.assertIn("3 0 2 1", ply_text)


if __name__ == "__main__":
    unittest.main()
