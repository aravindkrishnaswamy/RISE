#!/usr/bin/env python3
"""Repeatable stress test of RISE's external-harness surface (doc 93).

    tools/harness_stress.py <path-to-rise-binary> [--keep] [--call-timeout SECONDS]

Starts `rise mcp --new` in a temporary project and drives it the way a harness would,
asserting on every result: the strict-argument refusal, the guide, a staged build with a
hand-off answer that holds a forbidden light, a wrong prefix and an unresolved material,
framing, lighting and populating by hand-off, a small cloth that is baked, a save, a small
render job with an edit made while it runs, stale bases and tickets, paths outside the
project root, and a revert.  Every line the server prints on stdout must be JSON.

Prints a timing table; exits 0 if every assertion held, 1 otherwise, 2 if the server died
or stopped answering.  Standard library only; a few seconds on a development Mac.
"""
import argparse
import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import traceback
import threading
import time

PASS, FAIL = 0, 0
FAILURES = []
TIMINGS = []          # (step, seconds)
STDOUT_VIOLATIONS = []
DUPLICATE_KEYS = []    # doc 94 Q2 review P1-2: an object that carried a key twice (on the wire or in a tool's text)
JSON_MESSAGES = [0]    # how many were checked


def _no_duplicate_pairs(pairs):
    seen = set()
    for k, _ in pairs:
        if k in seen:
            DUPLICATE_KEYS.append(k)
        seen.add(k)
    return dict(pairs)


def strict_loads(text):
    """json.loads that records every object key seen twice (strict clients reject those)."""
    JSON_MESSAGES[0] += 1
    return json.loads(text, object_pairs_hook=_no_duplicate_pairs)


def check(ok, what):
    global PASS, FAIL
    if ok:
        PASS += 1
    else:
        FAIL += 1
        FAILURES.append(what)
        print("  FAIL: " + what)
    return ok


class ServerDied(Exception):
    pass


class Server:
    """One `rise mcp` child: newline-delimited JSON-RPC over stdio."""

    def __init__(self, binary, scene, root, env, call_timeout):
        self.call_timeout = call_timeout
        self.next_id = 0
        self.lines = queue.Queue()
        self.err = open(os.path.join(root, "stderr.txt"), "wb")
        self.proc = subprocess.Popen([binary, "mcp", "--new", scene], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=self.err, env=env)
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        for raw in self.proc.stdout:
            self.lines.put(raw)
        self.lines.put(None)

    def rpc(self, method, params):
        """Returns (response dict, seconds).  Raises ServerDied on EOF or timeout."""
        self.next_id += 1
        rid = self.next_id
        t0 = time.perf_counter()
        try:
            self.proc.stdin.write((json.dumps({"jsonrpc": "2.0", "id": rid, "method": method, "params": params}) + "\n").encode())
            self.proc.stdin.flush()
        except (BrokenPipeError, OSError):
            raise ServerDied("the server closed its input")
        deadline = t0 + self.call_timeout
        while True:
            left = deadline - time.perf_counter()
            if left <= 0:
                raise ServerDied("no answer to %s within %.0f s" % (method, self.call_timeout))
            try:
                raw = self.lines.get(timeout=left)
            except queue.Empty:
                raise ServerDied("no answer to %s within %.0f s" % (method, self.call_timeout))
            if raw is None:
                raise ServerDied("the server exited (status %s)" % self.proc.poll())
            try:
                msg = strict_loads(raw.decode("utf-8", "strict"))
            except Exception:
                STDOUT_VIOLATIONS.append(raw[:120])
                continue
            if msg.get("id") == rid:
                return msg, time.perf_counter() - t0

    def tool(self, name, args=None):
        """Returns (parsed result or None, raw response, seconds).  The parsed result is the JSON in the
        first text block; for an error result it is {"_error": text}."""
        resp, secs = self.rpc("tools/call", {"name": name, "arguments": args or {}})
        if "error" in resp:
            return None, resp, secs
        res = resp["result"]
        texts = [b["text"] for b in res.get("content", []) if b.get("type") == "text"]
        body = texts[0] if texts else ""
        try:
            obj = strict_loads(body)
        except ValueError:
            obj = {"_text": body}
        if res.get("isError"):
            obj = {"_error": body}
        return obj, resp, secs

    def close(self):
        try:
            self.proc.stdin.close()
        except Exception:
            pass
        try:
            return self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return -9


def C(keyword, **kv):
    """One chunk of scene text: keyword { name value ... }.  A list value repeats the line."""
    out = [keyword, "{"]
    for k, v in kv.items():
        for x in (v if isinstance(v, list) else [v]):
            out.append("\t%s %s" % (k, x))
    return "\n".join(out + ["}"])


class Steps:
    def __init__(self):
        self.name = None

    def __call__(self, name):
        self.name = name
        self.t0 = time.perf_counter()
        print("[%s]" % name)
        return self

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        TIMINGS.append((self.name, time.perf_counter() - self.t0))
        return False


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("binary", help="path to the rise executable (bin/rise, or RISE-GUI.app/Contents/MacOS/rise)")
    ap.add_argument("--keep", action="store_true", help="keep the temporary project directory")
    ap.add_argument("--media-path", help="RISE_MEDIA_PATH for the server (default: the repository this script is in)")
    ap.add_argument("--call-timeout", type=float, default=120.0, help="seconds to wait for one answer (default 120)")
    args = ap.parse_args()
    binary = os.path.abspath(args.binary)
    if not os.access(binary, os.X_OK):
        print("not an executable: " + binary)
        return 2

    root = tempfile.mkdtemp(prefix="rise_stress_")
    scene = os.path.join(root, "stress.RISEscene")
    env = dict(os.environ)
    # The media path (skills, templates) is the repository this script lives in, never an inherited value:
    # one that points at another checkout gives misleading failures.  --media-path overrides it.
    here = os.path.dirname(os.path.abspath(__file__))
    env["RISE_MEDIA_PATH"] = (args.media_path or os.path.dirname(here)).rstrip(os.sep) + os.sep
    t_start = time.perf_counter()
    srv = Server(binary, scene, root, env, args.call_timeout)
    step = Steps()
    code = 0
    try:
        run(srv, step, root)
    except ServerDied as e:
        print("SERVER DIED: %s" % e)
        FAILURES.append("server died: %s" % e)
        code = 2
    except Exception:
        # An unexpected failure of the script or of an answer's shape: report it as a failure, then still
        # print the summary and clean up.
        tb = traceback.format_exc()
        print(tb)
        FAILURES.append("unexpected exception in step '%s': %s" % (step.name, tb.strip().splitlines()[-1]))
        code = 2
    finally:
        status = srv.close()
        check(status == 0 or code == 2, "the server exits cleanly when its input closes (status %s)" % status)
        check(not STDOUT_VIOLATIONS, "stdout carried only JSON (%d stray lines: %s)" % (len(STDOUT_VIOLATIONS), STDOUT_VIOLATIONS[:2]))
        check(not DUPLICATE_KEYS and JSON_MESSAGES[0] > 50,
              "no JSON object on the wire or in a tool result carried a key twice (%d checked; duplicates: %s)"
              % (JSON_MESSAGES[0], DUPLICATE_KEYS[:5]))
        total = time.perf_counter() - t_start
        print("\n%-58s %8s" % ("step", "seconds"))
        for name, secs in TIMINGS:
            print("%-58s %8.2f" % (name, secs))
        print("%-58s %8.2f" % ("total", total))
        print("\n%d checks passed, %d failed" % (PASS, FAIL))
        for f in FAILURES:
            print("  - " + f)
        if not args.keep:
            shutil.rmtree(root, ignore_errors=True)
        else:
            print("project kept at " + root)
    if code:
        return code
    return 0 if FAIL == 0 else 1


def head_of(srv):
    d, _, _ = srv.tool("read_document", {"limit": 1})
    return d["headVersion"]


def wait_terminal(srv, tool, args, key, tries=40):
    last = None
    for _ in range(tries):
        d, _, _ = srv.tool(tool, args)
        last = (d or {}).get(key) or d
        if last and last.get("terminal"):
            return last
    return last


def run(srv, step, root):
    # ---------------------------------------------------------------- the front door
    with step("initialize, instructions, tools/list, guide"):
        resp, _ = srv.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "harness_stress", "version": "1"}})
        ins = resp["result"].get("instructions", "")
        check(0 < len(ins.encode()) <= 1200, "instructions are within 1200 bytes (%d)" % len(ins.encode()))
        check("working-with-rise" in ins, "instructions point at the working guide")
        resp, _ = srv.rpc("tools/list", {})
        tools = resp["result"]["tools"]
        nbytes = sum(len(json.dumps(t, separators=(",", ":"))) for t in tools)
        names = {t["name"] for t in tools}
        check(nbytes <= 68000, "tools/list is within its 68,000 byte gate (%d bytes, %d tools)" % (nbytes, len(tools)))
        for n in ("build_element", "light_scene", "frame_scene", "populate_scene", "file_build_plan", "sim_bake", "render_job_start", "save_scene"):
            check(n in names, "tools/list has %s" % n)
        idx, _, _ = srv.tool("read_skill", {})
        skills = [s["name"] for s in (idx or {}).get("skills", [])]
        check(skills[:1] == ["working-with-rise"], "the guide is first in the read_skill index (%s)" % skills[:2])
        g, _, _ = srv.tool("read_skill", {"name": "working-with-rise"})
        check(g and "markdown" in g and not g.get("truncated") and len(g["markdown"]) < 12000, "the guide comes back whole and is short")
        resp, _ = srv.rpc("prompts/get", {"name": "rise_build_scene", "arguments": {"description": "a crate"}})
        ptext = json.dumps(resp)
        check("working-with-rise" in ptext, "the rise_build_scene prompt points at the guide")

    # ---------------------------------------------------------------- strict arguments
    with step("strict arguments"):
        _, resp, _ = srv.tool("validate", {"document": "x"})
        err = resp.get("error", {})
        check(err.get("code") == -32602 and "'document'" in err.get("message", "") and "'text'" in err.get("message", ""),
              "validate{document} is -32602 and names 'text' (%s)" % err.get("message", "")[:120])
        _, resp, _ = srv.tool("propose_patches", {"patches": [{"target": "a", "param": "b", "value": "c", "valu": "d"}]})
        check("patches[0].valu" in resp.get("error", {}).get("message", ""), "an unknown key inside patches[0] is named with its path")
        v, _, _ = srv.tool("validate", {})
        check(v is not None and "_error" not in v, "validate with no arguments checks the open scene")

    # ---------------------------------------------------------------- doc 94 Q1 (headless: the scene part)
    with step("app_state, read_log"):
        a, _, _ = srv.tool("app_state", {})
        check(a and a.get("surface") == "headless" and a.get("window", {}).get("available") is False,
              "app_state answers headless, with no window")
        check(a and a.get("scene", {}).get("headVersion") == head_of(srv) and isinstance(a["scene"].get("unsavedChanges"), bool),
              "app_state's scene carries the head and the unsaved flag")
        lg, _, _ = srv.tool("read_log", {"limit": 5})
        check(lg and isinstance(lg.get("lines"), list) and isinstance(lg.get("next"), (int, float)), "read_log returns lines and a cursor")
        check("undo" not in names and "redo" not in names and "timeline" not in names, "undo / redo / timeline are not offered headless")

    # ---------------------------------------------------------------- staged build with a hostile answer
    with step("file_build_plan"):
        base = head_of(srv)
        plan, _, _ = srv.tool("file_build_plan", {"elements": [
            {"element": "crate", "pieces": ["box"], "construction": ["primitive"], "outline": "0 0; 1 0; 1 1; 0 1"},
            {"element": "lamp", "pieces": ["base", "shade"], "construction": ["lathe"], "outline": "0 0; 0.4 0; 0.2 1; 0 1"}]})
        check(plan and plan.get("filed") and plan.get("elementCount") == 2, "the plan is filed with two elements")
        check(plan and [e["rootObject"] for e in plan["elements"]] == ["crate_element_root", "lamp_element_root"], "each element has its root object")

    with step("build_element: forbidden light, wrong prefix, unresolved material"):
        t, _, _ = srv.tool("build_element", {"element": "crate", "height": 1.0})
        check(t and t.get("needsCompletion") and t.get("ticket") and t.get("step") == "build", "build_element hands off a prompt")
        before = head_of(srv)
        answer = "\n".join([
            C("uniformcolor_painter", name="crate_c", color="0.5 0.3 0.1"),
            C("lambertian_material", name="crate_m", reflectance="crate_c"),
            C("box_geometry", name="crate_g", width=1, height=1, depth=1),
            C("standard_object", name="crate_obj", geometry="crate_g", material="crate_m", position="0 0.5 0"),
            "ambient_light\n{\n\tname crate_amb\n\tpower 1\n}",
            C("uniformcolor_painter", name="bogus_c", color="1 0 0"),
            C("standard_object", name="crate_bad", geometry="crate_g", material="crate_nomat")])
        a, _, _ = srv.tool("build_element", {"ticket": t["ticket"], "completion": answer})
        landed = set((a or {}).get("landed", []))
        rejected = {r.get("name"): r.get("reason", "") for r in (a or {}).get("rejected", [])}
        check(landed == {"crate_c", "crate_m", "crate_g", "crate_obj"}, "exactly the four good chunks landed (%s)" % sorted(landed))
        check("bogus_c" in rejected and "prefix" in rejected["bogus_c"], "the wrong prefix is refused and says why")
        check("crate_amb" in rejected and "ambient_light" in rejected["crate_amb"], "the forbidden light is refused and says why")
        check("crate_bad" in rejected, "the unresolved material is refused (%s)" % rejected.get("crate_bad", "")[:100])
        check(a and a.get("headVersion", {}).get("revision", 0) > before.get("revision", 0), "the head moved for the chunks that landed")
        obj, _, _ = srv.tool("scene_inventory", {})
        check(obj and any(e["name"] == "crate_obj" and e.get("parent") == "crate_element_root" for e in obj.get("entries", [])),
              "crate_obj hangs under its element root")

    with step("finish_element, lamp by insert_chunks, place_element"):
        f, _, _ = srv.tool("finish_element", {})
        check(f is not None and "_error" not in f and f.get("element") in (None, "crate"), "finish_element closes the crate and opens the lamp")
        r, _, _ = srv.tool("insert_chunks", {"chunks": [
            C("uniformcolor_painter", name="lamp_c", color="0.9 0.8 0.3"),
            C("lambertian_material", name="lamp_m", reflectance="lamp_c"),
            C("lathe_geometry", name="lamp_g", profile_point=["0 0", "0.4 0", "0.4 0.05", "0.05 0.1", "0.05 0.7", "0.3 1", "0 1"], n_radial=24),
            C("standard_object", name="lamp_obj", geometry="lamp_g", material="lamp_m")]})
        check(r and r.get("applied") == 4, "the lamp's four chunks landed")
        f, _, _ = srv.tool("finish_element", {})
        check(f is not None and "_error" not in f, "finish_element closes the lamp")
        p, _, _ = srv.tool("place_element", {"element": "lamp", "position": "1.5 0 0"})
        check(p and p.get("ok", True) is not False and "_error" not in p, "place_element moves the lamp (%s)" % str(p)[:100])
        _, resp, _ = srv.tool("place_element", {"element": "lamp", "position": "1.5 0 0", "scal": 1})
        check(resp.get("error", {}).get("code") == -32602, "place_element{scal} is a misspelt argument, refused")

    with step("ground, frame_scene hand-off"):
        r, _, _ = srv.tool("insert_chunks", {"chunks": [
            C("uniformcolor_painter", name="ground_c", color="0.4 0.4 0.4"),
            C("lambertian_material", name="ground_m", reflectance="ground_c"),
            C("clippedplane_geometry", name="ground_g", pta="-9 0 -9", ptb="-9 0 9", ptc="9 0 9", ptd="9 0 -9"),
            C("standard_object", name="ground_obj", geometry="ground_g", material="ground_m")]})
        check(r and r.get("applied") == 4, "the ground landed")
        t, _, _ = srv.tool("frame_scene", {})
        check(t and t.get("needsCompletion"), "frame_scene hands off")
        a, _, _ = srv.tool("frame_scene", {"ticket": t["ticket"], "completion": C("pinhole_camera", location="4 2.5 6", lookat="0.7 0.5 0", up="0 1 0", fov=40)})
        check(a and a.get("ok") and a.get("action") == "patched", "the camera was patched (%s)" % (a or {}).get("action"))

    with step("light_scene hand-off (two steps)"):
        t, _, _ = srv.tool("light_scene", {})
        check(t and t.get("step") == "sources", "light_scene starts with the sources step")
        t2, _, _ = srv.tool("light_scene", {"ticket": t["ticket"], "completion": "a bright panel above and to the right of the crate"})
        check(t2 and t2.get("needsCompletion") and t2.get("step") == "build", "the second step is the build")
        a, _, _ = srv.tool("light_scene", {"ticket": t2["ticket"], "completion": C(
            "rect_light", name="sun_panel", center="3 5 3", size="3 3", facing="-0.4 -1 -0.4", color="1 1 1", exitance="25")})
        check(a and a.get("ok") and "sun_panel" in json.dumps(a), "the light landed")

    with step("populate_scene hand-off"):
        t, _, _ = srv.tool("populate_scene", {"notes": "two small crates"})
        check(t and t.get("needsCompletion"), "populate_scene hands off")
        a, _, _ = srv.tool("populate_scene", {"ticket": t["ticket"], "completion": "\n".join([
            C("standard_object", name="pop_a", geometry="crate_g", material="crate_m", position="-1.5 0.5 1", scale="0.6 0.6 0.6"),
            C("standard_object", name="pop_b", geometry="crate_g", material="crate_m", position="-2.5 0.5 -1", scale="0.5 0.5 0.5")])})
        check(a and len(a.get("created", [])) == 2, "both crates were created (%s)" % str((a or {}).get("created"))[:100])

    with step("render (headless: image block, no viewport fields)"):
        resp, secs = srv.rpc("tools/call", {"name": "render", "arguments": {"imageMaxEdge": 128}})
        content = resp.get("result", {}).get("content", [])
        check(any(b.get("type") == "image" for b in content), "render returns an image block")
        txt = strict_loads([b["text"] for b in content if b["type"] == "text"][0])
        check(txt.get("ok") and txt.get("meanR", 0) > 0, "the render is not black (meanR %.3f)" % txt.get("meanR", 0))
        check("viewportCamera" not in txt and "renderCamera" not in txt, "a headless render carries no viewport camera fields")
        v, _, _ = srv.tool("read_viewport", {})
        check(v and v.get("available") is False and v.get("reason") == "no_controller" and "viewportCamera" not in v, "read_viewport says no_controller")

    # ---------------------------------------------------------------- a tiny cloth, saved and baked
    with step("cloth: insert, save_scene, sim_bake"):
        r, _, _ = srv.tool("insert_chunks", {"chunks": [
            C("cloth_simulation", name="flag", cache="caches/flag", size_u="1", size_v="1", vertices_u="9", vertices_v="9",
              origin="-2 1.5 0", axis_u="1 0 0", axis_v="0 0 -1", frames="6", frame_rate="30", substeps="2", collider=["plane 0 0.03 0 0 1 0"]),
            C("simulated_mesh_geometry", name="flag_g", source="flag.surface", double_sided="TRUE"),
            C("standard_object", name="flag_obj", geometry="flag_g", material="crate_m")]})
        check(r and r.get("applied") == 3, "the cloth chunks landed")
        b, _, _ = srv.tool("sim_bake", {"simulation": "flag"})
        check(b and b.get("ok") is False and "save" in b.get("message", "").lower(), "a bake of an unsaved scene says to save first")
        s, _, _ = srv.tool("save_scene", {})
        check(s and s.get("ok") and s.get("status") == "saved", "save_scene saved")
        b, _, _ = srv.tool("sim_bake", {"simulation": "flag"})
        check(b and b.get("ok") and b.get("jobId"), "sim_bake started a job")
        job = wait_terminal(srv, "sim_wait", {"jobId": b["jobId"], "timeoutMs": 5000}, "job")
        check(job and job.get("state") == "finished", "the bake finished (%s)" % (job or {}).get("state"))
        sl, _, _ = srv.tool("sim_list", {})
        check(sl and sl["simulations"][0]["state"] == "complete" and sl["simulations"][0]["keyStatus"] == "current", "the cache is complete and current")
        _, resp, _ = srv.tool("sim_bake", {"simulaton": "flag"})
        check(resp.get("error", {}).get("code") == -32602, "sim_bake{simulaton} is refused as a misspelt argument")

    # ---------------------------------------------------------------- render job, edit while it runs
    with step("render job and an edit while it runs"):
        k, _, _ = srv.tool("render_job_start", {"width": 160, "height": 120, "samples": 4})
        check(k and k.get("ok") and k.get("jobId"), "the render job started (%s)" % str(k)[:100])
        h = head_of(srv)
        p, _, _ = srv.tool("propose_patch", {"target": "sun_panel", "kind": "rect_light", "param": "exitance", "value": "30"})
        check(p and p.get("applied"), "an edit lands while the job runs")
        st, _, _ = srv.tool("propose_patch", {"target": "sun_panel", "kind": "rect_light", "param": "exitance", "value": "31", "baseHeadVersion": h})
        check(st and st.get("status") == "conflict", "a stale baseHeadVersion is a conflict")
        job = wait_terminal(srv, "render_job_wait", {"jobId": k["jobId"], "timeoutMs": 5000}, "job")
        check(job and job.get("state") == "finished", "the job finished (%s)" % (job or {}).get("state"))
        outs = (job or {}).get("outputs") or []
        out0 = outs[0] if outs and isinstance(outs[0], str) else (outs[0].get("path") if outs and isinstance(outs[0], dict) else (job or {}).get("output"))
        if out0 and not os.path.isabs(out0):
            out0 = os.path.join(root, out0)
        check(out0 and os.path.isfile(out0) and os.path.getsize(out0) > 100 and os.path.realpath(out0).startswith(os.path.realpath(os.path.join(root, "rendered"))),
              "the image is under <root>/rendered/ (%s)" % out0)

    # ---------------------------------------------------------------- doc 94 Q6: animation and region jobs, bake resume
    with step("animation job, region job, sim_bake resume"):
        r, _, _ = srv.tool("insert_chunk", {"chunkText": "animation_options\n{\n\ttime_start 0\n\ttime_end 1\n\tnum_frames 3\n}\n"})
        check(r and r.get("applied"), "an animation_options chunk with 3 frames landed (%s)" % str(r)[:100])
        k, _, _ = srv.tool("render_job_start", {"width": 64, "height": 48, "samples": 2, "frames": {"start": 0, "end": 2},
                                                 "output": "stress_anim.png"})
        check(k and k.get("ok") and k.get("jobId"), "the 3-frame animation job started (%s)" % str(k)[:100])
        job = wait_terminal(srv, "render_job_wait", {"jobId": (k or {}).get("jobId", ""), "timeoutMs": 8000}, "job", tries=60)
        check(job and job.get("state") == "finished", "the animation job finished (%s)" % (job or {}).get("state"))
        fr = (job or {}).get("frames") or {}
        check(fr.get("done") == 3 and fr.get("total") == 3, "job.frames reports 3 of 3 (%s)" % fr)
        frames_on_disk = sorted(f for f in os.listdir(os.path.join(root, "rendered")) if f.startswith("stress_anim") and not "denoised" in f)
        check(len(frames_on_disk) == 3, "one file per frame under rendered/ (%s)" % frames_on_disk)
        k, _, _ = srv.tool("render_job_start", {"width": 64, "height": 48, "samples": 2, "frames": {"start": 0, "end": 99}})
        j2 = wait_terminal(srv, "render_job_wait", {"jobId": (k or {}).get("jobId", ""), "timeoutMs": 5000}, "job") if k and k.get("ok") else None
        check((k and k.get("ok") is False) or (j2 and j2.get("state") == "failed"), "a frame range past the animation is refused or fails (%s)" % str(k or j2)[:100])
        k, _, _ = srv.tool("render_job_start", {"width": 64, "height": 48, "samples": 2, "output": "stress_region.png",
                                                 "region": {"x": 8, "y": 8, "w": 24, "h": 16}})
        check(k and k.get("ok") and k.get("jobId"), "the region job started (%s)" % str(k)[:100])
        job = wait_terminal(srv, "render_job_wait", {"jobId": (k or {}).get("jobId", ""), "timeoutMs": 8000}, "job", tries=60)
        check(job and job.get("state") == "finished", "the region job finished (%s)" % (job or {}).get("state"))
        k, _, _ = srv.tool("render_job_start", {"width": 64, "height": 48, "samples": 2, "frames": {"start": 0}, "region": {"x": 0, "y": 0, "w": 8, "h": 8}})
        check(k and k.get("ok") is False, "frames and region cannot be combined (%s)" % str(k)[:100])
        k, resp, _ = srv.tool("render_job_start", {"width": 64, "height": 48, "region": {"x": 0, "y": 0, "w": 8}})
        check((k and (k.get("ok") is False or "_error" in k)) or "error" in resp, "a region without all four of x, y, w, h is refused")
        # The cache from the bake above is complete: there is nothing to continue.
        sl, _, _ = srv.tool("sim_list", {})
        b, _, _ = srv.tool("sim_bake", {"simulation": "flag", "resume": True})
        check(b and b.get("ok") is False and not b.get("jobId"), "sim_bake{resume} of a complete cache is refused, nothing queued (%s)" % str(b)[:120])
        sl2, _, _ = srv.tool("sim_list", {})
        check(sl and sl2 and sl["simulations"][0]["state"] == "complete" == sl2["simulations"][0]["state"], "the complete cache is untouched by the refused resume")
        b, resp, _ = srv.tool("sim_bake", {"simulation": "flag", "resume": True, "force": True})
        check(("error" in resp) or (b and (b.get("ok") is False or "_error" in b)), "resume takes no force (%s)" % str(b)[:100])

    # ---------------------------------------------------------------- stale tickets, paths outside the root
    with step("stale ticket, stale base, paths outside the root"):
        t, _, _ = srv.tool("light_scene", {})
        srv.tool("propose_patch", {"target": "sun_panel", "kind": "rect_light", "param": "exitance", "value": "27"})
        a, _, _ = srv.tool("light_scene", {"ticket": t["ticket"], "completion": "a lamp"})
        check(a and a.get("refusal") == "head_moved", "an edit retires the ticket (head_moved)")
        e, _, _ = srv.tool("insert_chunk", {"chunkText": "file_rasterizeroutput\n{\n\tpattern /tmp/evil\n\ttype PNG\n}\n"})
        check(e and e.get("applied") is False and "not an output location" in e.get("message", ""), "an output path outside the root is refused")
        c, _, _ = srv.tool("save_scene", {"copyTo": "../escape.RISEscene"})
        check(c and c.get("ok") is False and ".." in c.get("message", ""), "copyTo with .. is refused")
        check(not os.path.exists(os.path.join(os.path.dirname(root), "escape.RISEscene")), "nothing was written outside the root")
        c, _, _ = srv.tool("set_reference_image", {"name": "x", "path": "/etc/hosts"})
        check(c and c.get("ok") is False and c.get("reason") == "outside_root", "an absolute reference path is refused")
        c, _, _ = srv.tool("render_job_start", {"width": 160, "height": 120, "samples": 4, "output": "../x.png"})
        check(c and c.get("ok") is False, "a render job output outside rendered/ is refused (%s)" % str(c)[:100])

    # ---------------------------------------------------------------- revert
    with step("revert_to_revision"):
        doc, _, _ = srv.tool("read_document", {})
        check("exitance 27" in doc["document"] or "27" in doc["document"], "the document holds the latest edit")
        r, _, _ = srv.tool("revert_to_revision", {"revision": 1})
        check(r and r.get("applied"), "revert_to_revision applied (%s)" % str(r)[:100])
        doc2, _, _ = srv.tool("read_document", {})
        check("crate_obj" not in doc2["document"] and "sun_panel" not in doc2["document"], "the scene is back to the starter (revision 1): nothing built since remains")
        check(doc2["headVersion"]["revision"] > doc["headVersion"]["revision"], "the revert is a new head, not a rewind")


if __name__ == "__main__":
    sys.exit(main())
