#!/usr/bin/env bash
# Doc 92 S14: measure an EXTERNAL harness (Claude Code / Codex CLI / Gemini CLI)
# on an existing eval scenario, with no cooperation from the harness.
#
# OWNER-RUN.  This drives a real harness CLI, which spends the owner's own
# subscription / API quota.  Nothing in the repo or its tests runs it against a
# provider.  Harnesses authenticate themselves (their own login / env); this
# script never reads, stores or forwards a key.
#
# What it does, per run:
#   1. copies the scenario's scene to <out>/scene.RISEscene (the original is
#      never touched) and builds the harness's MCP config pointing at
#         <rise> mcp --scene <out>/scene.RISEscene --trajectory-dir <out>/rise
#   2. sends the scenario's prompt(s) to the harness, non-interactively
#   3. RISE itself records the session (initialize clientInfo, every tools/call
#      with args / result / bytes / latency / errors) in the ChatTrajectory
#      schema, plus the final scene, under <out>/rise/
#   4. grades the final scene against the scenario's own checkpoints with
#         <rise> --agent-eval-grade <scenario> <final scene> --trajectory <jsonl>
#      (finalText checkpoints are n/a: RISE never sees the model's words)
#   5. runs tools/trajectory_census.py on the trajectory and writes summary.json
#
# Usage:
#   tools/external_eval.sh <claude|codex|gemini> <scenario.json> [options]
#
# Options:
#   --rise <path>        the rise binary (default: <repo>/bin/rise)
#   --claude-bin <path>  Claude Code binary.  `claude` may NOT be on PATH; the desktop app's copy is
#                          ~/Library/Application Support/Claude/claude-code/<ver>/<hash>/claude.app/Contents/MacOS/claude
#   --codex-bin <path>   Codex CLI binary (default: codex on PATH)
#   --gemini-bin <path>  Gemini CLI binary (default: gemini on PATH)
#   --model <id>         model id passed to the harness (its own flag; default: the harness default)
#   --out <dir>          run directory (default: evals/runs/external/<scenario>__<harness>__<stamp>)
#   --timeout <sec>      kill the harness after this long (default 1800)
#   --dry-run            write the config, print the harness command, run nothing
#
# Claude Code flags used were checked against `claude --help` of v2.1.337.  The Codex and Gemini
# invocations follow docs/EXTERNAL_HARNESS.md section 3 and are UNVERIFIED against their current
# docs: check `codex exec --help` / `gemini --help` and adjust the two marked blocks below.

set -u

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HARNESS="${1:-}"
SCENARIO="${2:-}"
if [ -z "$HARNESS" ] || [ -z "$SCENARIO" ] || [ "$HARNESS" = "-h" ] || [ "$HARNESS" = "--help" ]; then
	sed -n '2,/^set -u/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'
	exit 2
fi
shift 2

RISE="$REPO/bin/rise"
CLAUDE_BIN="claude"
CODEX_BIN="codex"
GEMINI_BIN="gemini"
MODEL=""
OUT=""
TIMEOUT=1800
DRY=0
while [ $# -gt 0 ]; do
	case "$1" in
		--rise) RISE="$2"; shift 2 ;;
		--claude-bin) CLAUDE_BIN="$2"; shift 2 ;;
		--codex-bin) CODEX_BIN="$2"; shift 2 ;;
		--gemini-bin) GEMINI_BIN="$2"; shift 2 ;;
		--model) MODEL="$2"; shift 2 ;;
		--out) OUT="$2"; shift 2 ;;
		--timeout) TIMEOUT="$2"; shift 2 ;;
		--dry-run) DRY=1; shift ;;
		*) echo "external_eval: unknown option '$1'" >&2; exit 2 ;;
	esac
done

case "$HARNESS" in claude|codex|gemini) ;; *) echo "external_eval: harness must be claude, codex or gemini" >&2; exit 2 ;; esac
[ -f "$SCENARIO" ] || { echo "external_eval: scenario '$SCENARIO' not found" >&2; exit 2; }
[ -x "$RISE" ] || { echo "external_eval: rise binary '$RISE' not found; build it or pass --rise" >&2; exit 2; }
RISE="$(cd "$(dirname "$RISE")" && pwd)/$(basename "$RISE")"
SCENARIO="$(cd "$(dirname "$SCENARIO")" && pwd)/$(basename "$SCENARIO")"

# --- scenario -> scene file, prompt, autonomy -------------------------------
SCENARIO_ID="$(python3 -I - "$SCENARIO" <<'PY'
import json, sys
print(json.load(open(sys.argv[1]))["id"])
PY
)" || { echo "external_eval: could not read the scenario" >&2; exit 2; }

STAMP="$(date +%Y%m%d-%H%M%S)"
[ -n "$OUT" ] || OUT="$REPO/evals/runs/external/${SCENARIO_ID}__${HARNESS}__${STAMP}"
mkdir -p "$OUT/rise" "$OUT/work" || exit 2
OUT="$(cd "$OUT" && pwd)"
SCENE="$OUT/scene.RISEscene"

python3 -I - "$SCENARIO" "$REPO" "$SCENE" "$OUT/prompt.txt" "$OUT/autonomy.txt" <<'PY' || exit 2
import json, os, shutil, sys
scn, repo, scene_out, prompt_out, autonomy_out = sys.argv[1:6]
d = json.load(open(scn))
s = d.get("scene", {})
if "path" in s:
    p = s["path"] if os.path.isabs(s["path"]) else os.path.join(repo, s["path"])
    shutil.copyfile(p, scene_out)
else:
    open(scene_out, "w").write(s["inline"])
prompts = d.get("prompts", [])
texts = [p if isinstance(p, str) else p.get("text", "") for p in prompts]
if any(not isinstance(p, str) and p.get("images") for p in prompts):
    sys.stderr.write("external_eval: this scenario attaches images; they are not sent (text prompts only)\n")
open(prompt_out, "w").write("\n\n".join(texts))
open(autonomy_out, "w").write(d.get("autonomy", "commit"))
PY
PROMPT="$(cat "$OUT/prompt.txt")"
AUTONOMY="$(cat "$OUT/autonomy.txt")"
case "$AUTONOMY" in
	commit) RISE_ARGS=(mcp --scene "$SCENE" --trajectory-dir "$OUT/rise") ;;
	read) RISE_ARGS=(mcp --scene "$SCENE" --read-only --trajectory-dir "$OUT/rise") ;;
	*) echo "external_eval: scenario autonomy '$AUTONOMY' has no headless MCP equivalent" >&2; exit 2 ;;
esac

# --- harness MCP config + command -------------------------------------------
# One python helper writes the JSON (correct quoting for any path).
mcp_json() {  # mcp_json <out-file> <extra-server-keys-json>
	python3 -I - "$1" "$2" "$RISE" "$REPO/" "${RISE_ARGS[@]}" <<'PY'
import json, sys
out, extra, rise, media = sys.argv[1:5]
args = sys.argv[5:]
srv = {"command": rise, "args": args, "env": {"RISE_MEDIA_PATH": media}}
srv.update(json.loads(extra))
json.dump({"mcpServers": {"rise": srv}}, open(out, "w"), indent=2)
PY
}

CMD=()
CWD="$OUT/work"   # outside the repo, so no project CLAUDE.md / .mcp.json leaks in
case "$HARNESS" in
	claude)
		mcp_json "$OUT/mcp-config.json" '{}'
		# Built-in tools off, only the rise server allowed, anything else denied (dontAsk).
		CMD=("$CLAUDE_BIN" -p "$PROMPT" --mcp-config "$OUT/mcp-config.json" --strict-mcp-config
		     --tools "" --allowedTools mcp__rise --permission-mode dontAsk
		     --no-session-persistence --output-format json)
		[ -n "$MODEL" ] && CMD+=(--model "$MODEL")
		;;
	codex)
		# UNVERIFIED shape (docs/EXTERNAL_HARNESS.md section 3): per-run config overrides.
		ARGS_TOML="$(python3 -I -c 'import json,sys; print(json.dumps(sys.argv[1:]))' "${RISE_ARGS[@]}")"
		CMD=("$CODEX_BIN" exec --skip-git-repo-check
		     -c "mcp_servers.rise.command=\"$RISE\"" -c "mcp_servers.rise.args=$ARGS_TOML"
		     -c "mcp_servers.rise.env={RISE_MEDIA_PATH=\"$REPO/\"}" -c "mcp_servers.rise.tool_timeout_sec=120"
		     "$PROMPT")
		[ -n "$MODEL" ] && CMD=("${CMD[@]:0:3}" -m "$MODEL" "${CMD[@]:3}")
		;;
	gemini)
		# UNVERIFIED shape: project settings in the work dir.  `trust` auto-approves THIS server's tools
		# only (the server is the jailed headless RISE session on the copied scene).
		mkdir -p "$OUT/work/.gemini"
		mcp_json "$OUT/work/.gemini/settings.json" '{"timeout": 600000, "trust": true}'
		CMD=("$GEMINI_BIN" -p "$PROMPT" --allowed-mcp-server-names rise --output-format json)
		[ -n "$MODEL" ] && CMD+=(-m "$MODEL")
		;;
esac

if [ "$DRY" = 1 ]; then
	echo "external_eval (dry run): run dir $OUT"
	printf 'external_eval (dry run): cd %q &&' "$CWD"; printf ' %q' "${CMD[@]}"; echo
	exit 0
fi

# --- run the harness ---------------------------------------------------------
echo "external_eval: $HARNESS on $SCENARIO_ID -> $OUT" >&2
START=$(date +%s)
( cd "$CWD" && "${CMD[@]}" >"$OUT/harness.stdout" 2>"$OUT/harness.stderr" ) &
HPID=$!
( sleep "$TIMEOUT"; kill "$HPID" 2>/dev/null ) >/dev/null 2>&1 &   # detached from our stdout so a pipe reader is not held open by the sleep
WD=$!
wait "$HPID"; HRC=$?
kill "$WD" 2>/dev/null; wait "$WD" 2>/dev/null
WALL=$(( $(date +%s) - START ))
echo "external_eval: harness exited rc=$HRC after ${WALL}s" >&2

# --- collect RISE's own record and grade -------------------------------------
TRAJ="$(ls -t "$OUT"/rise/mcp-*.trajectory.jsonl 2>/dev/null | head -1)"
SIDE="${TRAJ%.trajectory.jsonl}.scene.RISEscene"
if [ -z "$TRAJ" ]; then
	echo "external_eval: RISE recorded no session; the harness never started or never reached the rise server (see $OUT/harness.stderr)" >&2
	exit 3
fi
GRADE_ARGS=("$SCENARIO"); [ -f "$SIDE" ] && GRADE_ARGS+=("$SIDE")
RISE_MEDIA_PATH="$REPO/" "$RISE" --agent-eval-grade "${GRADE_ARGS[@]}" --trajectory "$TRAJ" >"$OUT/grade.json" 2>"$OUT/grade.txt"
GRC=$?
python3 -I "$REPO/tools/trajectory_census.py" "$TRAJ" >"$OUT/census.txt" 2>&1

python3 -I - "$OUT" "$HARNESS" "$SCENARIO_ID" "$TRAJ" "$HRC" "$WALL" "$GRC" <<'PY'
import json, os, sys
out, harness, sid, traj, hrc, wall, grc = sys.argv[1:8]
tools = errors = bytes_ = 0
names = {}
client = None
for line in open(traj):
    try:
        r = json.loads(line)
    except ValueError:
        continue
    if r.get("run_type") == "session":
        client = r.get("mcp.client")
    if r.get("run_type") == "tool":
        tools += 1
        errors += 1 if r.get("error") else 0
        bytes_ += int(r.get("mcp.response_bytes", 0))
        names[r.get("name")] = names.get(r.get("name"), 0) + 1
try:
    grade = json.load(open(os.path.join(out, "grade.json")))
except (OSError, ValueError):
    grade = None
summary = {
    "harness": harness, "scenario": sid, "client": client, "harnessExit": int(hrc), "wallSeconds": int(wall),
    "toolCalls": tools, "toolErrors": errors, "responseBytes": bytes_, "toolHistogram": names,
    "gradeExit": int(grc),
    "allPassed": grade.get("allPassed") if grade else None,
    "checkpointFraction": grade.get("checkpointFraction") if grade else None,
    "notApplicable": grade.get("notApplicable") if grade else None,
}
json.dump(summary, open(os.path.join(out, "summary.json"), "w"), indent=2)
print(json.dumps(summary))
PY
echo "external_eval: grade.json, grade.txt, census.txt, summary.json in $OUT" >&2
exit $GRC
