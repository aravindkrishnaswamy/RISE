"""Native RISE ASCII SCENE 7 (.RISEscene) writer for Blender scenes.

Converts an exported ``exporter.SceneData`` + ``exporter.RenderSettingsData``
into a standalone v7 ``.RISEscene`` file plus Stanford ASCII ``.ply`` mesh
files in a sibling ``<stem>_meshes/`` directory so Blender scenes can be
opened directly in RISE-GUI or rendered headless via ``./bin/rise``.
"""

from __future__ import annotations

import math
import os
import re

from . import exporter


def _safe_ident(raw: str, fallback: str = "item") -> str:
    cleaned = re.sub(r"[^A-Za-z0-9_.-]+", "_", str(raw or "")).strip("._")
    return cleaned or fallback


def _fmt_f(value: float) -> str:
    return f"{float(value):.6g}"


def _fmt_vec3(v) -> str:
    return f"{_fmt_f(v[0])} {_fmt_f(v[1])} {_fmt_f(v[2])}"


def _transform_point(m: list[float], x: float, y: float, z: float) -> tuple[float, float, float]:
    return (
        m[0] * x + m[1] * y + m[2] * z + m[3],
        m[4] * x + m[5] * y + m[6] * z + m[7],
        m[8] * x + m[9] * y + m[10] * z + m[11],
    )


def _transform_normal(m: list[float], nx: float, ny: float, nz: float) -> tuple[float, float, float]:
    # Upper-left 3x3 inverse-transpose for correct normal transform under
    # non-uniform scale; falls back to raw 3x3 if singular.
    a00, a01, a02 = m[0], m[1], m[2]
    a10, a11, a12 = m[4], m[5], m[6]
    a20, a21, a22 = m[8], m[9], m[10]
    c00 = a11 * a22 - a12 * a21
    c01 = -(a10 * a22 - a12 * a20)
    c02 = a10 * a21 - a11 * a20
    c10 = -(a01 * a22 - a02 * a21)
    c11 = a00 * a22 - a02 * a20
    c12 = -(a00 * a21 - a01 * a20)
    c20 = a01 * a12 - a02 * a11
    c21 = -(a00 * a12 - a02 * a10)
    c22 = a00 * a11 - a01 * a10
    det = a00 * c00 + a01 * c01 + a02 * c02
    if abs(det) > 1.0e-12:
        rx = (c00 * nx + c01 * ny + c02 * nz) / det
        ry = (c10 * nx + c11 * ny + c12 * nz) / det
        rz = (c20 * nx + c21 * ny + c22 * nz) / det
    else:
        rx = a00 * nx + a01 * ny + a02 * nz
        ry = a10 * nx + a11 * ny + a12 * nz
        rz = a20 * nx + a21 * ny + a22 * nz
    mag = math.sqrt(rx * rx + ry * ry + rz * rz)
    if mag > 1.0e-12:
        return (rx / mag, ry / mag, rz / mag)
    return (0.0, 0.0, 1.0)


def _matrix_det3(m: list[float]) -> float:
    a00, a01, a02 = m[0], m[1], m[2]
    a10, a11, a12 = m[4], m[5], m[6]
    a20, a21, a22 = m[8], m[9], m[10]
    return (
        a00 * (a11 * a22 - a12 * a21)
        - a01 * (a10 * a22 - a12 * a20)
        + a02 * (a10 * a21 - a11 * a20)
    )


def _write_ply_mesh(mesh: exporter.MeshData, transform: list[float], ply_path: str) -> None:
    """Write a world-transformed triangle mesh as Stanford ASCII PLY."""
    verts = mesh.vertices
    norms = mesh.normals
    uvs = mesh.uvs
    vidx = mesh.vertex_indices
    nidx = mesh.normal_indices
    uidx = mesh.uv_indices

    num_tris = len(vidx) // 3
    has_norms = bool(norms) and len(nidx) == len(vidx)
    has_uvs = bool(uvs) and len(uidx) == len(vidx)
    flip_winding = _matrix_det3(transform) < 0.0

    # Expand per-corner so distinct normals/UVs at shared vertices are preserved.
    num_corners = num_tris * 3
    lines = [
        "ply",
        "format ascii 1.0",
        f"element vertex {num_corners}",
        "property float x",
        "property float y",
        "property float z",
    ]
    if has_norms:
        lines.extend(["property float nx", "property float ny", "property float nz"])
    if has_uvs:
        lines.extend(["property float s", "property float t"])
    lines.extend([
        f"element face {num_tris}",
        "property list uchar int vertex_indices",
        "end_header",
    ])

    for i in range(num_corners):
        vi = int(vidx[i]) * 3
        px, py, pz = _transform_point(transform, float(verts[vi]), float(verts[vi + 1]), float(verts[vi + 2]))
        parts = [f"{px:.7g}", f"{py:.7g}", f"{pz:.7g}"]
        if has_norms:
            ni = int(nidx[i]) * 3
            nx, ny, nz = _transform_normal(transform, float(norms[ni]), float(norms[ni + 1]), float(norms[ni + 2]))
            parts.extend([f"{nx:.7g}", f"{ny:.7g}", f"{nz:.7g}"])
        if has_uvs:
            ui = int(uidx[i]) * 2
            parts.extend([f"{float(uvs[ui]):.7g}", f"{float(uvs[ui + 1]):.7g}"])
        lines.append(" ".join(parts))

    for t in range(num_tris):
        b = t * 3
        if flip_winding:
            lines.append(f"3 {b} {b + 2} {b + 1}")
        else:
            lines.append(f"3 {b} {b + 1} {b + 2}")

    with open(ply_path, "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")


def _rasterizer_chunk_name(kind: int) -> str:
    return {
        1: "pathtracing_pel_rasterizer",
        2: "pathtracing_spectral_rasterizer",
        3: "bdpt_pel_rasterizer",
        4: "bdpt_spectral_rasterizer",
        5: "vcm_pel_rasterizer",
        6: "vcm_spectral_rasterizer",
        9: "auto_rasterizer",
        10: "auto_spectral_rasterizer",
    }.get(int(kind), "pathtracing_pel_rasterizer")


def _painter_chunk(p: exporter.PainterData) -> list[str]:
    if p.kind == exporter.PAINTER_UNIFORM:
        return [
            "uniformcolor_painter",
            "{",
            f"\tname\t\t\t{p.name}",
            f"\tcolor\t\t\t{_fmt_vec3(p.color)}",
            "\tcolorspace\t\tRec709RGB_Linear",
            "}",
            "",
        ]
    tex_chunks = {
        exporter.PAINTER_TEXTURE_PNG: "png_painter",
        exporter.PAINTER_TEXTURE_EXR: "exr_painter",
        exporter.PAINTER_TEXTURE_HDR: "hdr_painter",
        exporter.PAINTER_TEXTURE_TIFF: "tiff_painter",
        exporter.PAINTER_TEXTURE_JPEG: "jpg_painter",
    }
    if p.kind in tex_chunks and p.path:
        cs = "sRGB" if p.color_space == exporter.COLOR_SPACE_SRGB else "Rec709RGB_Linear"
        return [
            tex_chunks[p.kind],
            "{",
            f"\tname\t\t\t{p.name}",
            f"\tfile\t\t\t{p.path.replace(os.sep, '/')}",
            f"\tcolor_space\t\t{cs}",
            "}",
            "",
        ]
    if p.kind == exporter.PAINTER_EXPRESSION and p.expression:
        out = ["expression_painter", "{", f"\tname\t\t\t{p.name}"]
        raw_lines = [ln.strip() for ln in p.expression.splitlines() if ln.strip()]
        root_expr = "vec3(0, 0, 0)"
        for ln in raw_lines:
            if ln.startswith("def "):
                out.append(f"\t{ln}")
            else:
                root_expr = ln
        out.append(f"\texpr\t\t\t{root_expr}")
        out.extend(["}", ""])
        return out
    return [
        "uniformcolor_painter",
        "{",
        f"\tname\t\t\t{p.name}",
        f"\tcolor\t\t\t{_fmt_vec3(p.color)}",
        "\tcolorspace\t\tRec709RGB_Linear",
        "}",
        "",
    ]


def _material_chunk(m: exporter.MaterialData) -> list[str]:
    if m.model == exporter.MATERIAL_LAMBERT:
        return [
            "lambertian_material",
            "{",
            f"\tname\t\t\t{m.name}",
            f"\treflectance\t\t{m.diffuse_painter_name or 'none'}",
            "}",
            "",
        ]
    if m.model == exporter.MATERIAL_PBR_METALLIC_ROUGHNESS:
        out = [
            "pbr_metallic_roughness_material",
            "{",
            f"\tname\t\t\t{m.name}",
            f"\tbase_color\t\t{m.base_color_painter_name or 'none'}",
            f"\tmetallic\t\t{m.metallic_painter_name or '0.0'}",
            f"\troughness\t\t{m.roughness_painter_name or '0.5'}",
        ]
        if m.emission_painter_name:
            out.append(f"\temissive\t\t{m.emission_painter_name}")
        out.extend(["}", ""])
        return out
    if m.model == exporter.MATERIAL_DIELECTRIC:
        return [
            "dielectric_material",
            "{",
            f"\tname\t\t\t{m.name}",
            f"\ttau\t\t\t\t{m.tau_painter_name or '1 1 1'}",
            f"\tior\t\t\t\t{m.ior_painter_name or '1.5'}",
            f"\tscattering\t\t{m.scatter_painter_name or '1000000'}",
            "}",
            "",
        ]
    if m.model == exporter.MATERIAL_ROUGH_DIELECTRIC:
        return [
            "rough_dielectric_material",
            "{",
            f"\tname\t\t\t{m.name}",
            f"\tior\t\t\t\t{m.ior_painter_name or '1.5'}",
            f"\talphax\t\t\t{m.alpha_x_painter_name or '0.1'}",
            f"\talphay\t\t\t{m.alpha_y_painter_name or '0.1'}",
            "}",
            "",
        ]
    if m.model == exporter.MATERIAL_DIFFUSE_TRANSMISSION:
        return [
            "diffuse_transmission_material",
            "{",
            f"\tname\t\t\t{m.name}",
            f"\treflectance\t\t{m.diffuse_painter_name or 'none'}",
            f"\ttransmittance\t{m.tau_painter_name or 'none'}",
            "}",
            "",
        ]
    if m.model == exporter.MATERIAL_OREN_NAYAR_EON:
        return [
            "orennayar_material",
            "{",
            f"\tname\t\t\t{m.name}",
            f"\treflectance\t\t{m.diffuse_painter_name or 'none'}",
            f"\troughness\t\t{m.roughness_painter_name or '0.5'}",
            "\tmodel\t\t\tenergy_preserving",
            "}",
            "",
        ]
    if m.model == exporter.MATERIAL_RANDOMWALK_SSS:
        return [
            "randomwalk_sss_material",
            "{",
            f"\tname\t\t\t{m.name}",
            f"\tior\t\t\t\t{_fmt_f(m.subsurface_ior or 1.4)}",
            f"\tabsorption\t\t{m.subsurface_absorption or '0.1 0.1 0.1'}",
            f"\tscattering\t\t{m.subsurface_scattering or '1.0 1.0 1.0'}",
            f"\tg\t\t\t\t{_fmt_f(m.subsurface_g)}",
            f"\troughness\t\t{_fmt_f(m.subsurface_roughness)}",
            "}",
            "",
        ]
    return [
        "lambertian_material",
        "{",
        f"\tname\t\t\t{m.name}",
        f"\treflectance\t\t{m.diffuse_painter_name or m.base_color_painter_name or 'none'}",
        "}",
        "",
    ]


def write_risescene(
    scene_data: exporter.SceneData,
    render_settings: exporter.RenderSettingsData,
    filepath: str,
) -> str:
    """Write ``scene_data`` and ``render_settings`` to a native v7 ``.RISEscene`` file.

    Returns the normalized output path.
    """
    out_path = os.path.abspath(filepath)
    out_dir = os.path.dirname(out_path)
    stem = _safe_ident(os.path.splitext(os.path.basename(out_path))[0], fallback="scene")
    mesh_dir_name = f"{stem}_meshes"
    mesh_dir = os.path.join(out_dir, mesh_dir_name)
    os.makedirs(mesh_dir, exist_ok=True)
    os.makedirs(os.path.join(out_dir, "rendered"), exist_ok=True)

    cam = scene_data.camera
    lookat = (
        cam.location[0] + cam.forward[0],
        cam.location[1] + cam.forward[1],
        cam.location[2] + cam.forward[2],
    )

    lines: list[str] = [
        "RISE ASCII SCENE 7",
        "# Exported from Blender by the RISE Render Engine add-on",
        "",
        "standard_shader",
        "{",
        "\tname\t\t\tglobal",
        "\tshaderop\t\tDefaultPathTracing",
        "}",
        "",
        _rasterizer_chunk_name(getattr(render_settings, "rasterizer_kind", 1)),
        "{",
        f"\tsamples\t\t\t{max(1, int(getattr(render_settings, 'pixel_samples', 8)))}",
        "}",
        "",
        "file_rasterizeroutput",
        "{",
        f"\tpattern\t\t\trendered/{stem}",
        "\ttype\t\t\tPNG",
        "\tbpp\t\t\t\t8",
        "\tcolor_space\t\tsRGB",
        "}",
        "",
        "film",
        "{",
        f"\twidth\t\t\t{int(cam.width)}",
        f"\theight\t\t\t{int(cam.height)}",
        "}",
        "",
    ]

    if cam.projection_type == 1:
        sq = max(float(cam.width), float(cam.height), 1.0)
        vx = float(cam.ortho_scale) * (float(cam.width) / sq) * 0.5
        vy = float(cam.ortho_scale) * (float(cam.height) / sq) * 0.5
        lines.extend([
            "orthographic_camera",
            "{",
            f"\tlocation\t\t{_fmt_vec3(cam.location)}",
            f"\tlookat\t\t\t{_fmt_vec3(lookat)}",
            f"\tup\t\t\t\t{_fmt_vec3(cam.up)}",
            f"\tviewport_scale\t{_fmt_f(vx)} {_fmt_f(vy)}",
        ])
    elif cam.projection_type == 2:
        fov = max(1.0e-3, min(math.pi, float(cam.fov_y_radians)))
        scale = max(1.0e-4, min(2.0, 2.0 * math.sin(0.5 * fov)))
        lines.extend([
            "fisheye_camera",
            "{",
            f"\tlocation\t\t{_fmt_vec3(cam.location)}",
            f"\tlookat\t\t\t{_fmt_vec3(lookat)}",
            f"\tup\t\t\t\t{_fmt_vec3(cam.up)}",
            f"\tscale\t\t\t{_fmt_f(scale)}",
        ])
    else:
        fov_deg = math.degrees(float(cam.fov_y_radians))
        lines.extend([
            "pinhole_camera",
            "{",
            f"\tlocation\t\t{_fmt_vec3(cam.location)}",
            f"\tlookat\t\t\t{_fmt_vec3(lookat)}",
            f"\tup\t\t\t\t{_fmt_vec3(cam.up)}",
            f"\tfov\t\t\t\t{_fmt_f(fov_deg)}",
        ])
    if getattr(cam, "clip_start", 0.0) > 0.0:
        lines.append(f"\tnear_clip\t\t{_fmt_f(cam.clip_start)}")
    lines.extend(["}", ""])

    for p in scene_data.painters:
        lines.extend(_painter_chunk(p))

    for m in scene_data.materials:
        lines.extend(_material_chunk(m))

    mesh_by_name = {mesh.name: mesh for mesh in scene_data.meshes}
    for idx, obj in enumerate(scene_data.objects):
        if not getattr(obj, "visible", True):
            continue
        mesh = mesh_by_name.get(obj.geometry_name)
        if mesh is None or len(mesh.vertex_indices) < 3:
            continue
        safe_obj = _safe_ident(obj.name, fallback=f"obj_{idx}")
        geom_name = f"{safe_obj}_geom_{idx}"
        ply_filename = f"{geom_name}.ply"
        ply_abs = os.path.join(mesh_dir, ply_filename)
        ply_rel = f"{mesh_dir_name}/{ply_filename}"
        _write_ply_mesh(mesh, obj.transform, ply_abs)
        lines.extend([
            "plymesh_geometry",
            "{",
            f"\tname\t\t\t{geom_name}",
            f"\tfile\t\t\t{ply_rel}",
            f"\tdouble_sided\t{'TRUE' if mesh.double_sided else 'FALSE'}",
            f"\tface_normals\t{'TRUE' if mesh.use_face_normals else 'FALSE'}",
            "}",
            "",
            "standard_object",
            "{",
            f"\tname\t\t\t{safe_obj}",
            f"\tgeometry\t\t{geom_name}",
            f"\tmaterial\t\t{obj.material_name}",
            f"\tcasts_shadows\t{'TRUE' if obj.casts_shadows else 'FALSE'}",
            f"\treceives_shadows\t{'TRUE' if obj.receives_shadows else 'FALSE'}",
            "}",
            "",
        ])

    for lgt in scene_data.lights:
        if lgt.type == 0:  # Point
            lines.extend([
                "omni_light",
                "{",
                f"\tname\t\t\t{lgt.name}",
                f"\tpower\t\t\t{_fmt_f(lgt.intensity)}",
                f"\tcolor\t\t\t{_fmt_vec3(lgt.color)}",
                f"\tposition\t\t{_fmt_vec3(lgt.position)}",
                "}",
                "",
            ])
        elif lgt.type == 1:  # Spot
            target = (
                lgt.position[0] + lgt.direction[0],
                lgt.position[1] + lgt.direction[1],
                lgt.position[2] + lgt.direction[2],
            )
            lines.extend([
                "spot_light",
                "{",
                f"\tname\t\t\t{lgt.name}",
                f"\tpower\t\t\t{_fmt_f(lgt.intensity)}",
                f"\tcolor\t\t\t{_fmt_vec3(lgt.color)}",
                f"\tposition\t\t{_fmt_vec3(lgt.position)}",
                f"\ttarget\t\t\t{_fmt_vec3(target)}",
                f"\tinner\t\t\t{_fmt_f(math.degrees(lgt.spot_size * (1.0 - lgt.spot_blend)))}",
                f"\touter\t\t\t{_fmt_f(math.degrees(lgt.spot_size))}",
                "}",
                "",
            ])
        elif lgt.type == 2:  # Sun / Directional
            to_sun = (-lgt.direction[0], -lgt.direction[1], -lgt.direction[2])
            lines.extend([
                "directional_light",
                "{",
                f"\tname\t\t\t{lgt.name}",
                f"\tpower\t\t\t{_fmt_f(lgt.intensity)}",
                f"\tcolor\t\t\t{_fmt_vec3(lgt.color)}",
                f"\tdirection\t\t{_fmt_vec3(to_sun)}",
                "}",
                "",
            ])

    with open(out_path, "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines))
    return out_path
