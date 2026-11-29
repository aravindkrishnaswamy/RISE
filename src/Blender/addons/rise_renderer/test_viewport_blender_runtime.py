"""Runs INSIDE Blender (no add-on install; the last check needs the bridge
library built, the rest do not):

    blender -b --factory-startup --python-exit-code 1 \\
        --python test_viewport_blender_runtime.py

Checks the ABI v28 viewport fast path against a real depsgraph:

* ``export_scene`` records one ViewportInstanceRecord per tracked instance,
  naming the RISE objects each mesh instance became;
* ``scan_viewport_instance_transforms`` sees the same keys, so an unchanged
  scene plans no moves; moving a mesh plans exactly its RISE objects;
  moving a point light (nothing) or an area light (full), adding an object, or moving a collection-instance parent
  (whose instances share one persistent-id scheme) behaves as documented;
* ``viewport_camera_border`` reproduces the camera frame from the region's
  projection: the full region when the region has the render aspect, a
  centred letterbox when it does not;
* ``classify_depsgraph_updates`` on REAL depsgraph updates: selection,
  transform, material and light edits, frame changes (animated objects,
  a posed armature) classify as documented;
* end to end with the bridge library: a viewport worker builds from a real
  export, renders and polishes a frame, then moves an object natively (no
  full export) and re-renders a changed image.
"""

import importlib.util
import math
import os
import sys
import types

import bpy
from mathutils import Matrix

HERE = os.path.dirname(os.path.abspath(__file__))
if "rise_renderer" not in sys.modules:
    spec = importlib.util.spec_from_file_location(
        "rise_renderer", os.path.join(HERE, "__init__.py"), submodule_search_locations=[HERE])
    module = importlib.util.module_from_spec(spec)
    sys.modules["rise_renderer"] = module
    spec.loader.exec_module(module)
from rise_renderer import exporter, viewport  # noqa: E402

FAILURES = 0


def check(label, ok, detail=""):
    global FAILURES
    print(("PASS " if ok else "FAIL ") + label + (("  -- " + detail) if detail and not ok else ""))
    if not ok:
        FAILURES += 1


def depsgraph():
    graph = bpy.context.evaluated_depsgraph_get()
    graph.update()
    return graph


def export_records():
    scene_data, _ = exporter.export_scene(depsgraph(), allow_missing_camera=True)
    # Copies of the records the engine keeps, every field included.
    import dataclasses
    return scene_data, [dataclasses.replace(r, object_names=list(r.object_names), transform=list(r.transform))
                        for r in scene_data.viewport_instances]


def plan(records):
    return exporter.plan_viewport_transform_update(records, exporter.scan_viewport_instance_transforms(depsgraph()))


def test_records_and_moves():
    cube = bpy.data.objects["Cube"]
    scene_data, records = export_records()
    cube_objects = {o.name for o in scene_data.objects if o.name.startswith("obj")}
    named = {name for r in records for name in r.object_names}
    check("every exported RISE object is named by exactly one record",
          named == {o.name for o in scene_data.objects}, f"{named} vs {cube_objects}")
    check("unchanged scene plans no moves", plan(records) == {}, repr(plan(records)))

    light_records = [r for r in records if not r.object_names and not r.updatable]
    check("the factory point light is not tracked (the material-preview viewport cannot show it)",
          len(light_records) == 0, repr(light_records))

    cube.location.x += 2.0
    moves = plan(records)
    cube_record = next(r for r in records if r.object_names)
    check("moving the cube plans its RISE objects", moves is not None and set(moves) == set(cube_record.object_names),
          repr(moves))
    if moves:
        check("the planned matrix carries the new translation", abs(next(iter(moves.values()))[3] - 2.0) < 1e-5)

    # The engine keeps record transforms current after a fast move.
    scanned = exporter.scan_viewport_instance_transforms(depsgraph())
    for r in records:
        r.transform = scanned[r.key]
    check("after applying, the same pose plans nothing", plan(records) == {})

    light = bpy.data.objects["Light"]
    check("(setup) the factory light is a point light", light.data.type == "POINT", light.data.type)
    light.location.z += 1.0
    check("moving a point light plans nothing (the material-preview viewport cannot show it)", plan(records) == {})
    light.location.z -= 1.0
    check("moving the light back plans nothing again", plan(records) == {})
    area = bpy.data.lights.new("RISE test area", "AREA")
    area_obj = bpy.data.objects.new("RISE test area", area)
    bpy.context.scene.collection.objects.link(area_obj)
    _, area_records = export_records()
    area_obj.location.x += 1.0
    check("moving an area light (an emitting panel) needs a full export", plan(area_records) is None)
    area_obj.location.x -= 1.0
    _, area_records = export_records()
    area.type = "POINT"
    check("an area light turned into a point light needs a full export (its panel must go)", plan(area_records) is None)
    check("...and the classifier lets the scan decide (a SCAN, not nothing)",
          viewport.classify_depsgraph_updates([types.SimpleNamespace(id=area, is_updated_geometry=False,
                                                                     is_updated_shading=False, is_updated_transform=False)])
          == viewport.UPDATE_SCAN)
    bpy.data.objects.remove(area_obj)
    bpy.data.lights.remove(area)

    bpy.ops.mesh.primitive_uv_sphere_add(location=(0, 3, 0))
    check("adding an object needs a full export", plan(records) is None)
    bpy.data.objects.remove(bpy.context.active_object)
    check("removing it again restores the plan", plan(records) == {})


def test_transform_dependent_kinds_are_not_updatable():
    """A mesh with a linked Tangent graph (baked per instance in world space),
    hair and a volume re-export on a move: their records are not updatable."""
    scene = bpy.context.scene
    added = []

    # A linked Tangent on the ACTIVE UV map: detected as linked (no bake runs
    # for the active map, so the export stays fast).
    bpy.ops.mesh.primitive_plane_add(location=(0, -3, 0))
    plane = bpy.context.active_object
    plane.name = "RISE test tangent plane"
    added.append(plane)
    mat = bpy.data.materials.new("RISE test tangent material")
    mat.use_nodes = True
    principled = mat.node_tree.nodes.get("Principled BSDF")
    tangent = mat.node_tree.nodes.new("ShaderNodeTangent")
    tangent.direction_type = "UV_MAP"
    mat.node_tree.links.new(tangent.outputs["Tangent"], principled.inputs["Tangent"])
    plane.data.materials.append(mat)

    hair_data = bpy.data.hair_curves.new("RISE test hair")
    hair_data.add_curves([4])
    hair_obj = bpy.data.objects.new("RISE test hair", hair_data)
    scene.collection.objects.link(hair_obj)
    added.append(hair_obj)

    volume_data = bpy.data.volumes.new("RISE test volume")
    volume_obj = bpy.data.objects.new("RISE test volume", volume_data)
    scene.collection.objects.link(volume_obj)
    added.append(volume_obj)

    _, records = export_records()
    keys = {key for key, _ in exporter.scan_viewport_instance_transforms(depsgraph()).items()}

    def record_for(obj):
        key = exporter.viewport_instance_key(types.SimpleNamespace(persistent_id=(0,) * 8, object=obj),
                                             obj, False)
        return next((r for r in records if r.key == key), None), key in keys

    for obj, label in ((plane, "a linked-Tangent mesh"), (hair_obj, "hair"), (volume_obj, "a volume")):
        record, scanned = record_for(obj)
        check(f"{label} is recorded", record is not None and scanned,
              f"record={record!r} scanned={scanned}")
        check(f"{label}'s record is not updatable (a move re-exports)", record is not None and not record.updatable,
              repr(record))
        obj.location.x += 1.0
        check(f"moving {label} needs a full export", plan(records) is None)
        obj.location.x -= 1.0

    for obj in added:
        bpy.data.objects.remove(obj)
    bpy.data.materials.remove(mat)
    bpy.data.hair_curves.remove(hair_data)
    bpy.data.volumes.remove(volume_data)


def test_collection_instances():
    collection = bpy.data.collections.new("rise_probe_collection")
    probe = bpy.data.objects.new("rise_probe_mesh", bpy.data.objects["Cube"].data)
    collection.objects.link(probe)
    empties = []
    for i in range(3):
        empty = bpy.data.objects.new(f"rise_probe_instancer_{i}", None)
        empty.instance_type = "COLLECTION"
        empty.instance_collection = collection
        empty.location = (5.0 * (i + 1), 0.0, 0.0)
        bpy.context.scene.collection.objects.link(empty)
        empties.append(empty)
    scene_data, records = export_records()
    keys = [r.key for r in records]
    check("collection instances get distinct keys", len(keys) == len(set(keys)) and len(scene_data.viewport_instances) == len(records))
    instance_records = [r for r in records if r.key[0] == 1]
    check("three collection instances are tracked", len(instance_records) == 3, repr(instance_records))
    empties[1].location.y += 1.0
    moves = plan(records)
    check("moving one instancer moves only that instance's objects",
          moves is not None and len(moves) >= 1 and all(abs(m[7] - 1.0) < 1e-5 for m in moves.values()), repr(moves))
    for empty in empties:
        bpy.data.objects.remove(empty)
    bpy.data.objects.remove(probe)
    bpy.data.collections.remove(collection)


def _fake_view(camera, width, height):
    graph = depsgraph()
    camera_eval = camera.evaluated_get(graph)
    projection = camera_eval.calc_matrix_camera(graph, x=width, y=height)
    region = types.SimpleNamespace(width=width, height=height)
    rv3d = types.SimpleNamespace(perspective_matrix=projection @ camera_eval.matrix_world.inverted(),
                                 is_perspective=True, view_perspective="CAMERA")
    return region, rv3d, camera_eval


def test_camera_border():
    scene = bpy.context.scene
    scene.render.resolution_x = 1600
    scene.render.resolution_y = 900
    scene.render.pixel_aspect_x = 1.0
    scene.render.pixel_aspect_y = 1.0
    camera = scene.camera

    region, rv3d, camera_eval = _fake_view(camera, 800, 450)
    border = exporter.viewport_camera_border(region, rv3d, camera_eval, scene)
    check("matching aspect: the border is the whole region",
          border is not None and all(abs(a - b) < 0.5 for a, b in zip(border, (0, 0, 800, 450))), repr(border))

    # A 4:3 region looking through the same 16:9 frame (the projection is
    # built for the region, AUTO sensor fit) letterboxes vertically.
    region, rv3d, camera_eval = _fake_view(camera, 800, 600)
    border = exporter.viewport_camera_border(region, rv3d, camera_eval, scene)
    expected_h = 800 * 9 / 16
    check("16:9 frame in a 4:3 region is a centred letterbox",
          border is not None and abs(border[2] - 800) < 0.5 and abs(border[3] - expected_h) < 0.5
          and abs(border[1] - (600 - expected_h) / 2) < 0.5, repr(border))

    graph = depsgraph()
    space = types.SimpleNamespace(use_local_camera=False, camera=None, lens=50.0, clip_start=0.1)
    camera_data, rect = exporter.viewport_render_view(region, rv3d, space, graph, max_dim=960)
    check("camera view renders at the render aspect",
          abs(camera_data.width / camera_data.height - 16 / 9) < 0.01, f"{camera_data.width}x{camera_data.height}")
    check("camera view draws into the border", all(abs(a - b) < 1e-6 for a, b in zip(rect, border)))

    # A 3D View's LOCAL camera (use_local_camera) is the one the Rendered
    # viewport looks through; F12 over that view gets it as the engine's
    # camera_override, which the export honours too.
    other_data = bpy.data.cameras.new("RISE test local camera")
    other = bpy.data.objects.new("RISE test local camera", other_data)
    scene.collection.objects.link(other)
    other.location = (7.0, -3.0, 2.0)
    region, rv3d, _ = _fake_view(other, 800, 450)
    graph = depsgraph()
    local_space = types.SimpleNamespace(use_local_camera=True, camera=other, lens=50.0, clip_start=0.1)
    local_data, _ = exporter.viewport_render_view(region, rv3d, local_space, graph, max_dim=960)
    check("the viewport looks through the 3D View's local camera",
          all(abs(a - b) < 1e-4 for a, b in zip(local_data.location, (7.0, -3.0, 2.0))), repr(local_data.location))
    scene_data, _ = exporter.export_scene(graph, camera_override=other)
    check("the export honours a render's camera_override",
          all(abs(a - b) < 1e-4 for a, b in zip(scene_data.camera.location, (7.0, -3.0, 2.0))), repr(scene_data.camera.location))
    scene_data, _ = exporter.export_scene(graph)
    check("...and uses the scene camera without one",
          not all(abs(a - b) < 1e-4 for a, b in zip(scene_data.camera.location, (7.0, -3.0, 2.0))), repr(scene_data.camera.location))
    bpy.data.objects.remove(other)
    bpy.data.cameras.remove(other_data)


def test_geometry_nodes_component_of_another_type():
    """A Grease Pencil object whose Geometry Nodes output a MESH: the mesh
    arrives as an instance of its GP owner, typed MESH, and must be exported,
    recorded and scanned (dispatch on the evaluated type, as Cycles does)."""
    scene = bpy.context.scene
    gp_data = bpy.data.grease_pencils.new("RISE test gp")
    gp_obj = bpy.data.objects.new("RISE test gp", gp_data)
    scene.collection.objects.link(gp_obj)
    gp_obj.location = (0.0, 6.0, 0.0)
    tree = bpy.data.node_groups.new("RISE test gp to mesh", "GeometryNodeTree")
    tree.interface.new_socket("Geometry", in_out="INPUT", socket_type="NodeSocketGeometry")
    tree.interface.new_socket("Geometry", in_out="OUTPUT", socket_type="NodeSocketGeometry")
    output = tree.nodes.new("NodeGroupOutput")
    cube = tree.nodes.new("GeometryNodeMeshCube")
    tree.links.new(cube.outputs["Mesh"], output.inputs[0])
    modifier = gp_obj.modifiers.new("GN", "NODES")
    modifier.node_group = tree

    graph = depsgraph()
    kinds = [(inst.object.type, inst.is_instance) for inst in graph.object_instances
             if getattr(inst.object, "original", None) == gp_obj or inst.instance_object == gp_obj]
    check("(premise) the GP object's realized mesh is a MESH-typed depsgraph instance",
          ("MESH", True) in kinds or ("MESH", False) in kinds, repr(kinds))
    scene_data, records = export_records()
    gp_records = [r for r in records if r.key and r.key[0] == 1 and r.key[1] == exporter._pointer_or_zero(gp_obj)]
    check("the realized mesh is recorded for the viewport", len(gp_records) == 1 and bool(gp_records[0].object_names),
          repr(gp_records))
    exported = {o.name for o in scene_data.objects}
    check("...and exported as a RISE object", bool(gp_records) and set(gp_records[0].object_names) <= exported,
          f"{gp_records} vs {sorted(exported)[:8]}")
    check("the scan sees the same keys (a new GP-owned mesh is not a phantom change)", plan(records) == {},
          repr(plan(records)))
    instancers = exporter.viewport_snapshot_instancers(exporter.scan_viewport_instance_snapshot(depsgraph()))
    check("the GP object counts as an instancer in the snapshot", exporter._pointer_or_zero(gp_obj) in instancers)

    gp_obj.modifiers.remove(modifier)
    after = exporter.scan_viewport_instance_snapshot(depsgraph())
    check("removing the modifier drops the mesh from the snapshot",
          exporter._pointer_or_zero(gp_obj) not in exporter.viewport_snapshot_instancers(after))
    bpy.data.objects.remove(gp_obj)
    bpy.data.grease_pencils.remove(gp_data)
    bpy.data.node_groups.remove(tree)


def test_classifier_on_real_updates():
    # A depsgraph update stream from a real edit: a material change must be FULL.
    mat = bpy.data.objects["Cube"].active_material
    seen = {}

    def handler(scene, graph):
        seen["kind"] = viewport.classify_depsgraph_updates(graph.updates)

    bpy.app.handlers.depsgraph_update_post.append(handler)
    try:
        mat.diffuse_color = (0.2, 0.3, 0.4, 1.0)
        depsgraph()
        check("a material edit classifies as a full update", seen.get("kind") == viewport.UPDATE_FULL, repr(seen))
        seen.clear()
        bpy.data.objects["Cube"].location.x += 0.5
        depsgraph()
        check("an object move classifies as a scan", seen.get("kind") == viewport.UPDATE_SCAN, repr(seen))
        seen.clear()
        cube = bpy.data.objects["Cube"]
        cube.select_set(not cube.select_get())
        depsgraph()
        check("a selection change is not a full update",
              seen.get("kind") in (viewport.UPDATE_NONE, viewport.UPDATE_SCAN), repr(seen))
    finally:
        bpy.app.handlers.depsgraph_update_post.remove(handler)

    # Playback: a keyframed move reaches the depsgraph as a SHADING update
    # (ID_RECALC_ANIMATION) on a frame change.  With the frame change it is
    # a scan, and the snapshot shows a move with an unchanged fingerprint.
    cube = bpy.data.objects["Cube"]
    scene = bpy.context.scene
    cube.location = (0.0, 0.0, 0.0)
    cube.keyframe_insert("location", frame=1)
    cube.location = (2.0, 0.0, 0.0)
    cube.keyframe_insert("location", frame=10)
    scene.frame_set(1)
    before = exporter.scan_viewport_instance_snapshot(depsgraph())
    frames = {}

    def frame_handler(scene, graph):
        frames["kind"] = viewport.classify_depsgraph_updates(graph.updates, frame_changed=True)
        frames["shading"] = any(u.is_updated_shading for u in graph.updates
                                if getattr(u.id, "name", "") == "Cube")

    bpy.app.handlers.frame_change_post.append(frame_handler)
    try:
        scene.frame_set(5)
    finally:
        bpy.app.handlers.frame_change_post.remove(frame_handler)
    after = exporter.scan_viewport_instance_snapshot(depsgraph())
    check("the frame change reaches the depsgraph as a shading update on the animated object",
          frames.get("shading") is True, repr(frames))
    check("a keyframed move on a frame change classifies as a scan (not a full re-export)",
          frames.get("kind") == viewport.UPDATE_SCAN, repr(frames))
    check("...the snapshot sees the move with an unchanged shading fingerprint",
          before != after and not exporter.viewport_shading_changed(before, after))
    cube.animation_data_clear()
    scene.frame_set(1)

    # A posed rig: pose evaluation sets the armature's GEOMETRY flag, but RISE
    # renders nothing for it, so on a frame change it is a scan.
    arm_data = bpy.data.armatures.new("RISE test rig")
    rig = bpy.data.objects.new("RISE test rig", arm_data)
    scene.collection.objects.link(rig)
    bpy.context.view_layer.objects.active = rig
    bpy.ops.object.mode_set(mode="EDIT")
    bone = arm_data.edit_bones.new("b")
    bone.head, bone.tail = (0, 0, 0), (0, 0, 1)
    bpy.ops.object.mode_set(mode="POSE")
    pose_bone = rig.pose.bones["b"]
    pose_bone.rotation_mode = "XYZ"
    pose_bone.rotation_euler = (0, 0, 0)
    pose_bone.keyframe_insert("rotation_euler", frame=1)
    pose_bone.rotation_euler = (1, 0, 0)
    pose_bone.keyframe_insert("rotation_euler", frame=10)
    bpy.ops.object.mode_set(mode="OBJECT")
    scene.frame_set(1)
    rig_frames = {}

    def rig_handler(scene, graph):
        rig_frames["kind"] = viewport.classify_depsgraph_updates(graph.updates, frame_changed=True)
        rig_frames["geometry"] = any(u.is_updated_geometry for u in graph.updates
                                     if getattr(u.id, "name", "") == "RISE test rig" and u.id.bl_rna.identifier == "Object")

    bpy.app.handlers.frame_change_post.append(rig_handler)
    try:
        scene.frame_set(5)
    finally:
        bpy.app.handlers.frame_change_post.remove(rig_handler)
    check("a posed armature reaches the depsgraph with its GEOMETRY flag on a frame change",
          rig_frames.get("geometry") is True, repr(rig_frames))
    check("...and classifies as a scan, not a full re-export", rig_frames.get("kind") == viewport.UPDATE_SCAN, repr(rig_frames))
    bpy.data.objects.remove(rig)
    bpy.data.armatures.remove(arm_data)
    scene.frame_set(1)


def test_worker_end_to_end_with_bridge():
    """Real bridge library: build on the worker, render, fast-move, re-render."""
    import dataclasses
    import time
    from rise_renderer import bridge

    try:
        bridge.get_capabilities()
    except bridge.BridgeError as exc:
        check("bridge library available for the end-to-end check", False, str(exc))
        return
    scene_data, render_settings = exporter.export_scene(depsgraph(), allow_missing_camera=True)
    records = [exporter.ViewportInstanceRecord(r.key, list(r.object_names), list(r.transform), r.updatable)
               for r in scene_data.viewport_instances]
    camera = dataclasses.replace(scene_data.camera, width=48, height=27)
    renderer = viewport.ViewportRenderer()
    try:
        renderer.submit_scene(scene_data, render_settings)
        renderer.request(camera, ("e2e", 0))

        def wait_frame(after_serial, polished=None, timeout=60.0):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                frame = renderer.latest_frame()
                if frame is not None and frame.serial > after_serial and (polished is None or frame.polished == polished):
                    return frame
                if renderer.error:
                    return None
                time.sleep(0.02)
            return None

        first = wait_frame(0, polished=False)
        check("worker renders a 1-spp frame from a real export", first is not None, str(renderer.error))
        polished = wait_frame(first.serial if first else 0, polished=True)
        check("worker polishes the same view once idle", polished is not None, str(renderer.error))
        if polished is None:
            return
        before = list(polished.image.rgba)

        cube = bpy.data.objects["Cube"]
        cube.location.x += 6.0  # out of the camera's view
        moves = plan(records)
        check("moving the cube is a fast move", bool(moves), repr(moves))
        renderer.submit_moves(moves or {})
        moved = wait_frame(polished.serial, polished=True)
        check("worker re-renders after the native move", moved is not None, str(renderer.error))
        check("no full export was requested", not renderer.take_needs_full_export())
        if moved is not None:
            delta = sum(abs(a - b) for a, b in zip(before, moved.image.rgba))
            check("the moved cube changes the image", delta > 1.0, f"delta={delta}")
        cube.location.x -= 6.0
    finally:
        renderer.stop(join_timeout=30.0)
        check("worker stops and closes its session", not renderer.alive)


def main():
    import rise_renderer
    rise_renderer.register()  # scene.rise (render settings) is a registered PointerProperty
    test_records_and_moves()
    test_transform_dependent_kinds_are_not_updatable()
    test_collection_instances()
    test_camera_border()
    test_geometry_nodes_component_of_another_type()
    test_classifier_on_real_updates()
    test_worker_end_to_end_with_bridge()
    print("VIEWPORT %d failure(s)" % FAILURES)
    sys.exit(1 if FAILURES else 0)


main()
