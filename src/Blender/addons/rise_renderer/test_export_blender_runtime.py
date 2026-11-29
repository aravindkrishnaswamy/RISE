"""Runs INSIDE Blender with the native bridge built (src/Blender/native):

    blender -b --factory-startup --python-exit-code 1 \\
        --python test_export_blender_runtime.py

End-to-end check of File > Export > RISE Scene (rise.export_risescene):

* the operator writes the .RISEscene through the native bridge (ABI v28,
  rise_blender_export_scene) by way of a render pass, and restores the
  scene's render engine, compositing, sequencer and Freestyle settings
  afterwards;
* the render pass runs in its own Render Result slot: the user's last
  render survives it (same image before and after), and a second export
  reuses that slot;
* the export uses the RENDER depsgraph: a Subdivision modifier with
  different viewport and render levels exports the render level's
  geometry (checked through the exported mesh's triangle count);
* the written file has the film / camera / mesh / object / light / shader /
  rasterizer chunks and names the scene's `Cube`, and its mesh assets sit
  in `<stem>_assets/` (the factory scene has no texture);
"""

import importlib.util
import os
import sys
import tempfile

import bpy

HERE = os.path.dirname(os.path.abspath(__file__))
if "rise_renderer" not in sys.modules:
    spec = importlib.util.spec_from_file_location(
        "rise_renderer", os.path.join(HERE, "__init__.py"), submodule_search_locations=[HERE])
    module = importlib.util.module_from_spec(spec)
    sys.modules["rise_renderer"] = module
    spec.loader.exec_module(module)
import rise_renderer  # noqa: E402

FAILURES = 0


def check(label, ok, detail=""):
    global FAILURES
    print(("PASS " if ok else "FAIL ") + label + (("  -- " + detail) if detail and not ok else ""))
    if not ok:
        FAILURES += 1


def risemesh_triangle_count(path):
    """Polygon count from a .risemesh v5 header walk (TriangleMeshGeometryIndexed::Serialize)."""
    import struct
    with open(path, "rb") as f:
        data = f.read()
    pos = 8 + 4 + 1  # signature, version, face-normals flag
    for stride in (24, 24, 16, 24):  # points, normals, coords (2 doubles), colors
        (count,) = struct.unpack_from("<I", data, pos)
        pos += 4 + count * stride
    (polygons,) = struct.unpack_from("<I", data, pos)
    return polygons


def main():
    rise_renderer.register()
    scene = bpy.context.scene
    original_engine = scene.render.engine  # the factory default (EEVEE): the operator must restore it
    scene.render.use_compositing = True
    scene.render.use_sequencer = True
    scene.render.use_freestyle = True  # the pass turns it off: it must come back
    scene.render.resolution_x = 64
    scene.render.resolution_y = 48
    scene.render.resolution_percentage = 100

    cube = bpy.data.objects["Cube"]
    subsurf = cube.modifiers.new("Subdivision", "SUBSURF")
    subsurf.levels = 0          # viewport: the 12-triangle cube
    subsurf.render_levels = 2   # render: 6 faces * 16 quads * 2 = 192 triangles

    # A second enabled view layer: the export must make ONE pass (for the
    # active layer), not a pass per layer with the rest rendering for real.
    scene.view_layers.new("Second Layer")
    check("File > Export lists the RISE exporter",
          any(getattr(fn, "__name__", "") == "_export_menu_entry"
              for fn in getattr(bpy.types.TOPBAR_MT_file_export, "_dyn_ui_initialize", lambda: [])()))

    # A real render first, saved, so the export can be checked not to wipe it.
    out_dir = tempfile.mkdtemp(prefix="rise_export_runtime_")
    scene.render.engine = "CYCLES"
    scene.cycles.samples = 2
    scene.cycles.device = "CPU"
    bpy.ops.render.render()
    before = os.path.join(out_dir, "before.png")
    bpy.data.images["Render Result"].save_render(before)
    scene.render.engine = original_engine

    path = os.path.join(out_dir, "my scene.RISEscene")
    # Under `blender -b` Blender ignores render(layer=...) and calls the
    # engine once per enabled view layer: the export must run in exactly one
    # of them and every other must return without a real render.
    from rise_renderer import bridge as bridge_module, engine as engine_module
    real_renders = []
    original_render_scene = bridge_module.render_scene

    def counting_render_scene(*args, **kwargs):
        real_renders.append(1)
        return original_render_scene(*args, **kwargs)

    claims = []
    original_claim = engine_module._PendingSceneExport.claim.__func__

    def counting_claim(cls, depsgraph):
        result = original_claim(cls, depsgraph)
        claims.append((depsgraph.view_layer.name, result[0] is not None, result[1]))
        return result

    bridge_module.render_scene = counting_render_scene
    engine_module._PendingSceneExport.claim = classmethod(counting_claim)
    try:
        result = bpy.ops.rise.export_risescene(filepath=path)
    finally:
        bridge_module.render_scene = original_render_scene
        engine_module._PendingSceneExport.claim = classmethod(original_claim)
    check("operator finished", result == {"FINISHED"}, repr(result))
    check("the export pass makes no real render, whichever view layers Blender calls", not real_renders, repr(real_renders))
    check("the export ran in the ACTIVE view layer's pass",
          [c for c in claims if c[1]] == [(bpy.context.view_layer.name, True, False)], repr(claims))
    # Under -b the operator switches the other enabled layers off for the
    # pass (each would cost a RENDER-mode depsgraph evaluation before claim()
    # skipped it), so Blender makes exactly one pass; claim() still skips any
    # other pass while armed (a GUI Freestyle stroke pass, for one).
    check("under -b the export makes exactly ONE pass (the other layers are off for it)",
          not bpy.app.background or len(claims) == 1, repr(claims))
    check("any other pass was skipped", all(c[2] for c in claims if not c[1]), repr(claims))
    check("...and every view layer's Use for Rendering is back on", all(layer.use for layer in scene.view_layers),
          repr([(layer.name, layer.use) for layer in scene.view_layers]))
    check("render engine restored", scene.render.engine == original_engine, scene.render.engine)
    check("compositing restored", scene.render.use_compositing is True)
    check("sequencer restored", scene.render.use_sequencer is True)
    check("freestyle restored", scene.render.use_freestyle is True)
    check("scene file written", os.path.isfile(path), path)
    if not os.path.isfile(path):
        print("EXPORT %d failure(s)" % FAILURES)
        sys.exit(1)

    with open(path, encoding="utf-8") as f:
        text = f.read()
    check("file is RISE ASCII SCENE 7", text.startswith("RISE ASCII SCENE 7"))
    for keyword in ("film", "pinhole_camera", "risemesh_geometry", "standard_object", "omni_light", "standard_shader"):
        check(f"file has a {keyword} chunk", f"\n{keyword}\n" in text)
    check("file has a rasterizer chunk", "_rasterizer\n{" in text)
    check("file names the scene's Cube", "Cube" in text)

    # "my scene" needs sanitising, so its stem carries a hash of the raw name.
    asset_dirs = [n for n in os.listdir(out_dir) if n.endswith("_assets")]
    check("one assets folder, named from a hashed sanitised stem", len(asset_dirs) == 1 and asset_dirs[0].startswith("my_scene-"),
          repr(asset_dirs))
    assets = os.path.join(out_dir, asset_dirs[0]) if asset_dirs else out_dir
    check("the assets folder carries the export marker", os.path.isfile(os.path.join(assets, ".rise_blender_export")))
    meshes = [n for n in os.listdir(assets) if n.endswith(".risemesh")] if os.path.isdir(assets) else []
    check("mesh assets written beside the scene", bool(meshes), repr(os.listdir(out_dir)))
    if meshes:
        counts = sorted(risemesh_triangle_count(os.path.join(assets, n)) for n in meshes)
        check("the render depsgraph's Subdivision level was exported (192 triangles, not the viewport's 12)",
              192 in counts and 12 not in counts, repr(counts))

    render_result = bpy.data.images["Render Result"]
    check("the export leaves one render slot active as before", render_result.render_slots.active_index == 0,
          repr(render_result.render_slots.active_index))
    after = os.path.join(out_dir, "after.png")
    render_result.save_render(after)
    with open(before, "rb") as a, open(after, "rb") as b:
        check("the user's last render survives the export (same image before and after)", a.read() == b.read())

    # A second export to the same path overwrites cleanly, and reuses the
    # export's render slot (RenderSlots cannot remove one, so a fresh slot
    # per export would grow the list without bound).
    slot_count = len(render_result.render_slots)
    result = bpy.ops.rise.export_risescene(filepath=path)
    check("re-export to the same path finished", result == {"FINISHED"}, repr(result))
    check("a second export adds no render slot", len(render_result.render_slots) == slot_count,
          "%d -> %d" % (slot_count, len(render_result.render_slots)))
    check("...and still restores the active slot", render_result.render_slots.active_index == 0,
          repr(render_result.render_slots.active_index))

    # A real render into the "RISE export" slot, then the active slot moved
    # away: the next export must not overwrite that (newest) render.
    slots = render_result.render_slots
    export_index = next(i for i, slot in enumerate(slots) if slot.name == "RISE export")
    slots.active_index = export_index
    scene.render.engine = "CYCLES"
    bpy.ops.render.render()
    scene.render.engine = original_engine
    in_export_slot = os.path.join(out_dir, "in_export_slot.png")
    render_result.save_render(in_export_slot)
    slots.active_index = 0
    result = bpy.ops.rise.export_risescene(filepath=path)
    check("export after a real render into the export slot finished", result == {"FINISHED"}, repr(result))
    slots.active_index = export_index
    after_export = os.path.join(out_dir, "in_export_slot_after.png")
    try:
        render_result.save_render(after_export)  # raises if the export emptied the slot
        saved = True
    except RuntimeError:
        saved = False
    slots.active_index = 0
    survived = False
    if saved:
        with open(in_export_slot, "rb") as a, open(after_export, "rb") as b:
            survived = a.read() == b.read()
    check("...and the render in that slot survives (a further export slot was used)", survived)

    # Under -b (no window) Blender's context view layer can be one with "Use
    # for Rendering" off.  (a) Another layer is enabled: that one -- the
    # layer `blender -b -f` renders -- is exported.  (b) None is: the
    # context's layer is switched on for the pass and back off after.
    from rise_renderer import engine as engine_module

    def export_recording_layer():
        seen = []
        original = engine_module._PendingSceneExport.claim.__func__

        def recording(cls, depsgraph):
            result = original(cls, depsgraph)
            if result[0] is not None:
                seen.append((depsgraph.view_layer.name, depsgraph.view_layer.use))
            return result

        engine_module._PendingSceneExport.claim = classmethod(recording)
        try:
            try:
                outcome = bpy.ops.rise.export_risescene(filepath=path)
            except RuntimeError as exc:  # the operator's reported error
                outcome = {"CANCELLED", str(exc)[:80]}
        finally:
            engine_module._PendingSceneExport.claim = classmethod(original)
        return outcome, seen

    layers = list(scene.view_layers)
    first_layer, second_layer = layers[0], layers[1]
    first_layer.use = False
    try:
        result, seen = export_recording_layer()
        check("(a) export with the context's layer disabled finished", result == {"FINISHED"}, repr(result))
        check("(a) ...and exported the enabled layer", seen == [(second_layer.name, True)], repr(seen))
        check("(a) ...leaving Use for Rendering as it was", first_layer.use is False and second_layer.use is True)
        second_layer.use = False
        result, seen = export_recording_layer()
        check("(b) export with NO layer enabled finished", result == {"FINISHED"}, repr(result))
        check("(b) ...with the context's layer switched on for the pass", len(seen) == 1 and seen[0][1] is True, repr(seen))
        check("(b) ...and switched back off after", first_layer.use is False and second_layer.use is False)
    finally:
        first_layer.use = True
        second_layer.use = True

    # A folder at the assets path that a RISE export did not write is never replaced.
    user_path = os.path.join(out_dir, "mine.RISEscene")
    user_assets = os.path.join(out_dir, "mine_assets")
    os.makedirs(user_assets)
    keep = os.path.join(user_assets, "precious.psd")
    with open(keep, "w") as f:
        f.write("user data")
    try:
        result = bpy.ops.rise.export_risescene(filepath=user_path)
    except RuntimeError:
        result = {"CANCELLED"}
    check("export refuses to replace a user folder at the assets path", result == {"CANCELLED"}, repr(result))
    check("the user's file is untouched", os.path.isfile(keep))

    rise_renderer.unregister()
    print("EXPORT %d failure(s)" % FAILURES)
    sys.exit(1 if FAILURES else 0)


main()
