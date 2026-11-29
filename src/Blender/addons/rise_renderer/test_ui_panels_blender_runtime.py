"""Runs INSIDE Blender (no add-on install needed):

    blender -b --factory-startup --python-exit-code 1 \\
        --python test_ui_panels_blender_runtime.py

Checks that RISE is a usable authoring engine in the Properties editor and
the Shader Editor:

* ``bl_use_shading_nodes_custom`` is False, which is what Blender's
  ``shader_tree_poll`` reads to keep shader node trees available for any
  engine other than Cycles.
* the stock engine-agnostic panels RISE depends on (material slots, material
  preview, camera depth of field) list RISE, and the ones RISE replaces
  (``DATA_PT_light``, which draws only the type row, and ``DATA_PT_spot``,
  a child of the EEVEE light panel) do not -- including panels that share
  their ``COMPAT_ENGINES`` set object, such as ``NODE_DATA_PT_light``.
* every RISE panel's ``poll``/``draw`` runs against real data and every
  property it draws exists on that data (a recording layout stands in for
  ``UILayout``, which background mode cannot build).
* unregister leaves no stock panel listing RISE.
"""

import importlib.util
import os
import sys
import types

import bpy

HERE = os.path.dirname(os.path.abspath(__file__))
if "rise_renderer" not in sys.modules:
    spec = importlib.util.spec_from_file_location(
        "rise_renderer", os.path.join(HERE, "__init__.py"), submodule_search_locations=[HERE])
    module = importlib.util.module_from_spec(spec)
    sys.modules["rise_renderer"] = module
    spec.loader.exec_module(module)
import rise_renderer  # noqa: E402
from rise_renderer import ui  # noqa: E402

FAILURES = 0
ENGINE = "RISE_RENDER"


def check(label, ok, detail=""):
    global FAILURES
    print(("PASS " if ok else "FAIL ") + label + (("  -- " + detail) if detail and not ok else ""))
    if not ok:
        FAILURES += 1


class RecordingLayout:
    """Duck-typed UILayout: records every prop() and checks it exists."""

    def __init__(self, sink):
        self._sink = sink
        self.use_property_split = False
        self.use_property_decorate = True
        self.active = True

    def _child(self, *args, **kwargs):
        return RecordingLayout(self._sink)

    row = column = box = split = _child

    def prop(self, data, name, **kwargs):
        self._sink.append((data, name))

    def prop_decorator(self, data, name, **kwargs):
        self._sink.append((data, name))

    def template_node_view(self, ntree, node, socket):
        self._sink.append(("node_view", ntree, node, socket))

    def label(self, **kwargs):
        self._sink.append(("label", kwargs.get("text", "")))

    def separator(self, **kwargs):
        pass

    def operator(self, *args, **kwargs):
        return types.SimpleNamespace()


def run_panel(panel_cls, context):
    sink = []
    # Panels are bpy_structs and cannot be instantiated here; draw() only
    # touches self.layout, so a stand-in self is enough.
    panel = types.SimpleNamespace(layout=RecordingLayout(sink))
    panel_cls.draw(panel, context)
    return sink


def check_props_exist(label, sink):
    for entry in sink:
        if entry and entry[0] in ("node_view", "label"):
            continue
        data, name = entry
        check(f"{label}: '{name}' exists", hasattr(data, name), f"{type(data).__name__} has no '{name}'")


def main():
    rise_renderer.register()
    scene = bpy.context.scene
    scene.render.engine = ENGINE

    check("bl_use_shading_nodes_custom is False",
          getattr(rise_renderer.engine.RISEBlenderRenderEngine, "bl_use_shading_nodes_custom", True) is False)

    for name in ui._EXTRA_STOCK_PANELS:
        cls = getattr(bpy.types, name, None)
        check(f"{name} lists RISE", cls is not None and ENGINE in cls.COMPAT_ENGINES)
    for name in ("DATA_PT_light", "NODE_DATA_PT_light", "DATA_PT_spot"):
        cls = getattr(bpy.types, name, None)
        if cls is not None:
            check(f"{name} does not list RISE", ENGINE not in cls.COMPAT_ENGINES)

    cube = bpy.data.objects["Cube"]
    mat = cube.active_material
    world = scene.world
    ctx = types.SimpleNamespace(engine=ENGINE, scene=scene, view_layer=bpy.context.view_layer,
                                material=mat, world=world, light=None, camera=None)

    for cls, data_label in ((ui.RISE_MATERIAL_PT_surface, "material"), (ui.RISE_WORLD_PT_surface, "world")):
        check(f"{cls.__name__} polls", bool(cls.poll(ctx)))
        sink = run_panel(cls, ctx)
        views = [e for e in sink if e and e[0] == "node_view"]
        check(f"{cls.__name__} draws one node view", len(views) == 1, repr(sink))
        if views:
            check(f"{cls.__name__} node view is the {data_label} Surface socket",
                  views[0][3].name == "Surface", views[0][3].name)
        check_props_exist(cls.__name__, sink)

    # The material Surface panel must show the CYCLES-targeted output the
    # exporter translates, not the EEVEE one, when both exist.
    tree = mat.node_tree
    eevee_out = tree.nodes.new("ShaderNodeOutputMaterial")
    eevee_out.target = "EEVEE"
    cycles_out = tree.nodes.new("ShaderNodeOutputMaterial")
    cycles_out.target = "CYCLES"
    emission = tree.nodes.new("ShaderNodeEmission")
    tree.links.new(emission.outputs[0], cycles_out.inputs["Surface"])
    sink = run_panel(ui.RISE_MATERIAL_PT_surface, ctx)
    views = [e for e in sink if e and e[0] == "node_view"]
    check("material Surface panel shows the CYCLES-targeted output",
          bool(views) and views[0][2] == cycles_out, repr(views))

    for light_type in ("POINT", "SPOT", "SUN", "AREA"):
        light = bpy.data.lights.new(f"probe_{light_type}", light_type)
        lctx = types.SimpleNamespace(engine=ENGINE, light=light)
        check(f"RISE_LIGHT_PT_light polls for {light_type}", bool(ui.RISE_LIGHT_PT_light.poll(lctx)))
        sink = run_panel(ui.RISE_LIGHT_PT_light, lctx)
        names = {e[1] for e in sink if e and e[0] not in ("node_view", "label")}
        check(f"{light_type} light panel draws energy and color", {"energy", "color"} <= names, repr(names))
        check_props_exist(f"{light_type} light panel", sink)
        beam = bool(ui.RISE_LIGHT_PT_beam_shape.poll(lctx))
        check(f"Beam Shape polls only for SPOT ({light_type})", beam == (light_type == "SPOT"))
        if beam:
            sink = run_panel(ui.RISE_LIGHT_PT_beam_shape, lctx)
            check_props_exist("Beam Shape", sink)

    sink = run_panel(ui.RISE_VIEWLAYER_PT_passes, ctx)
    names = {e[1] for e in sink}
    check("Passes panel draws the AOV toggles compute_aov_mask reads",
          {"use_pass_z", "use_pass_normal", "use_pass_diffuse_color"} <= names, repr(names))
    check_props_exist("Passes panel", sink)

    rise_renderer.unregister()
    stock = [p.__name__ for p in bpy.types.Panel.__subclasses__()
             if not p.__name__.startswith(("RISE_", "_RISE"))
             and ENGINE in (getattr(p, "COMPAT_ENGINES", None) or ())]
    check("unregister leaves no stock panel listing RISE", not stock, repr(stock))

    print("UIPANELS %d failure(s)" % FAILURES)
    sys.exit(1 if FAILURES else 0)


main()
