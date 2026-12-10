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
#   2. sends the scenario's prompt(s), as ONE message, to the harness,
#      non-interactively, from a fresh temp directory outside the repo
#   3. RISE itself records the session (initialize clientInfo, every tools/call
#      with args / result / bytes / latency / errors) in the ChatTrajectory
#      schema, plus the final scene, under <out>/rise/
#   4. grades the final scene against the scenario's own checkpoints with
#         <rise> --agent-eval-grade <scenario> <final scene> --trajectory <jsonl>
#      (finalText and the LLM-/user-turn-only trajectory fields are n/a: RISE
#      never sees the model's words or the user turns)
#   5. runs tools/trajectory_census.py on the trajectory and writes summary.json
#      (including the exact harness flags, the isolation mode and the prompt)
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
#   --isolation <mode>   Claude Code only: basic (default) | safe | bare.  See ISOLATION below.
#   --out <dir>          run directory (default: evals/runs/external/<scenario>__<harness>__<stamp>)
#   --timeout <sec>      kill the harness after this long (default 1800)
#   --dry-run            write the config, print the harness command, run nothing
#
# Exit codes: 0 graded, all graded checkpoints passed    1 graded, some failed
#             2 could not grade                          3 harness timed out
#             4 harness exited non-zero                  5 RISE recorded no session
#             64 usage error                             130 interrupted
#             (timeout beats 4 beats the grade code; summary.json always carries all of them)
#
# PROCESSES.  The harness runs in its own process group together with the `rise mcp` server it
# spawns.  On timeout, Ctrl-C (INT), TERM, HUP or normal exit the whole group is sent TERM, then
# KILL after 5 s, and the timeout watchdog is killed too.
#
# ISOLATION (Claude Code, flags checked against `claude --help` of v2.1.337).  A measurement should
# not be steered by the owner's own Claude Code setup.  Always: the harness cwd is a fresh temp dir
# outside the repo (so the repo's CLAUDE.md / .mcp.json are never found by walking up), built-in
# tools are off (--tools ""), only the generated MCP config is used (--strict-mcp-config), only
# mcp__rise is allowed and everything else is denied (--permission-mode dontAsk), no session is
# saved.  Per --isolation:
#   basic  --setting-sources local --disable-slash-commands --settings '{"autoMemoryEnabled":false,
#          "disableAllHooks":true}'.  User settings/hooks/plugins are not read.  NOT covered by flags:
#          ~/.claude/CLAUDE.md and auto-memory may still load (the two --settings keys are
#          best-effort; verify against your version).
#   safe   basic + --safe-mode, which disables ALL customizations including CLAUDE.md.  Its help
#          text lists "MCP servers" among them: check that rise still appears (a run that never
#          reaches RISE exits 5 with "RISE recorded no session").
#   bare   --bare: skips hooks, plugins, auto-memory and CLAUDE.md discovery, but Claude Code then
#          reads ONLY ANTHROPIC_API_KEY (never OAuth/keychain), so it needs an API key in the env.
# Codex and Gemini get the temp-dir cwd and a per-run config only; their own user configuration
# (~/.codex, ~/.gemini) is NOT isolated.  Their invocations follow docs/EXTERNAL_HARNESS.md section 3
# and are UNVERIFIED: check `codex exec --help` / `gemini --help` and adjust the marked blocks.

set -u
set -m   # job control: every background job gets its own process group

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HARNESS="${1:-}"
SCENARIO="${2:-}"
if [ -z "$HARNESS" ] || [ -z "$SCENARIO" ] || [ "$HARNESS" = "-h" ] || [ "$HARNESS" = "--help" ]; then
	sed -n '2,/^set -u/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'
	exit 64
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
ISOLATION="basic"
while [ $# -gt 0 ]; do
	case "$1" in
		--rise) RISE="$2"; shift 2 ;;
		--claude-bin) CLAUDE_BIN="$2"; shift 2 ;;
		--codex-bin) CODEX_BIN="$2"; shift 2 ;;
		--gemini-bin) GEMINI_BIN="$2"; shift 2 ;;
		--model) MODEL="$2"; shift 2 ;;
		--isolation) ISOLATION="$2"; shift 2 ;;
		--out) OUT="$2"; shift 2 ;;
		--timeout) TIMEOUT="$2"; shift 2 ;;
		--dry-run) DRY=1; shift ;;
		*) echo "external_eval: unknown option '$1'" >&2; exit 64 ;;
	esac
done

case "$HARNESS" in claude|codex|gemini) ;; *) echo "external_eval: harness must be claude, codex or gemini" >&2; exit 64 ;; esac
case "$ISOLATION" in basic|safe|bare) ;; *) echo "external_eval: --isolation must be basic, safe or bare" >&2; exit 64 ;; esac
[ -f "$SCENARIO" ] || { echo "external_eval: scenario '$SCENARIO' not found" >&2; exit 64; }
[ -x "$RISE" ] || { echo "external_eval: rise binary '$RISE' not found; build it or pass --rise" >&2; exit 64; }
RISE="$(cd "$(dirname "$RISE")" && pwd)/$(basename "$RISE")"
SCENARIO="$(cd "$(dirname "$SCENARIO")" && pwd)/$(basename "$SCENARIO")"

# --- scenario -> scene file, prompt, autonomy -------------------------------
SCENARIO_ID="$(python3 -I - "$SCENARIO" <<'PY'
import json, sys
print(json.load(open(sys.argv[1]))["id"])
PY
)" || { echo "external_eval: could not read the scenario" >&2; exit 64; }

STAMP="$(date +%Y%m%d-%H%M%S)"
[ -n "$OUT" ] || OUT="$REPO/evals/runs/external/${SCENARIO_ID}__${HARNESS}__${STAMP}"
mkdir -p "$OUT/rise" "$OUT/work" || exit 64
chmod 700 "$OUT" "$OUT/rise" "$OUT/work"
OUT="$(cd "$OUT" && pwd)"
SCENE="$OUT/scene.RISEscene"

python3 -I - "$SCENARIO" "$REPO" "$SCENE" "$OUT/prompt.txt" "$OUT/autonomy.txt" <<'PY' || exit 64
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
	*) echo "external_eval: scenario autonomy '$AUTONOMY' has no headless MCP equivalent" >&2; exit 64 ;;
esac

# --- the harness's working directory: fresh, OUTSIDE the repo ----------------
CWD="$(mktemp -d "${TMPDIR:-/tmp}/rise-ext-eval.XXXXXX")" || exit 64
case "$CWD/" in "$REPO"/*) echo "external_eval: temp dir '$CWD' is inside the repo; set TMPDIR elsewhere" >&2; rmdir "$CWD"; exit 64 ;; esac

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
PROMPT_IDX=-1   # index of the prompt in CMD (left out of the recorded flags)
case "$HARNESS" in
	claude)
		mcp_json "$OUT/mcp-config.json" '{}'
		CMD=("$CLAUDE_BIN" -p "$PROMPT" --mcp-config "$OUT/mcp-config.json" --strict-mcp-config
		     --tools "" --allowedTools mcp__rise --permission-mode dontAsk
		     --no-session-persistence --output-format json)
		PROMPT_IDX=2
		case "$ISOLATION" in
			basic|safe)
				CMD+=(--setting-sources local --disable-slash-commands
				      --settings '{"autoMemoryEnabled":false,"disableAllHooks":true}')
				[ "$ISOLATION" = safe ] && CMD+=(--safe-mode)
				;;
			bare) CMD+=(--bare) ;;
		esac
		[ -n "$MODEL" ] && CMD+=(--model "$MODEL")
		;;
	codex)
		# UNVERIFIED shape (docs/EXTERNAL_HARNESS.md section 3): per-run config overrides.
		ARGS_TOML="$(python3 -I -c 'import json,sys; print(json.dumps(sys.argv[1:]))' "${RISE_ARGS[@]}")"
		CMD=("$CODEX_BIN" exec --skip-git-repo-check
		     -c "mcp_servers.rise.command=\"$RISE\"" -c "mcp_servers.rise.args=$ARGS_TOML"
		     -c "mcp_servers.rise.env={RISE_MEDIA_PATH=\"$REPO/\"}" -c "mcp_servers.rise.tool_timeout_sec=120"
		     "$PROMPT")
		PROMPT_IDX=$(( ${#CMD[@]} - 1 ))
		[ -n "$MODEL" ] && CMD=("${CMD[@]:0:3}" -m "$MODEL" "${CMD[@]:3}") && PROMPT_IDX=$(( PROMPT_IDX + 2 ))
		;;
	gemini)
		# UNVERIFIED shape: project settings in the (temp) work dir.  `trust` auto-approves THIS server's
		# tools only (the server is the jailed headless RISE session on the copied scene).
		mkdir -p "$CWD/.gemini"
		mcp_json "$CWD/.gemini/settings.json" '{"timeout": 600000, "trust": true}'
		CMD=("$GEMINI_BIN" -p "$PROMPT" --allowed-mcp-server-names rise --output-format json)
		PROMPT_IDX=2
		[ -n "$MODEL" ] && CMD+=(-m "$MODEL")
		;;
esac

# The exact flags, prompt left out (it is in prompt.txt and summary.json).
python3 -I - "$OUT/harness-command.json" "$PROMPT_IDX" "$HARNESS" "$ISOLATION" "$CWD" "${CMD[@]}" <<'PY'
import json, sys
out, idx, harness, iso, cwd = sys.argv[1:6]
cmd = sys.argv[6:]
idx = int(idx)
flags = [("<prompt>" if i == idx else a) for i, a in enumerate(cmd)]
json.dump({"harness": harness, "isolation": iso if harness == "claude" else None, "cwd": cwd, "argv": flags},
          open(out, "w"), indent=2)
PY

if [ "$DRY" = 1 ]; then
	echo "external_eval (dry run): run dir $OUT"
	printf 'external_eval (dry run): cd %q &&' "$CWD"; printf ' %q' "${CMD[@]}"; echo
	rmdir "$CWD" 2>/dev/null; rm -rf "$CWD"
	exit 0
fi

# --- process-group management ------------------------------------------------
HPID=""; WD=""; CLEANED=0; TIMED_OUT=0
group_alive() { kill -0 -- "-$1" 2>/dev/null; }
stop_group() {  # stop_group <pgid>: TERM, up to 5 s grace, then KILL; reaps the leader if it is ours
	local g="$1" i=0
	kill -TERM -- "-$g" 2>/dev/null || return 0   # no members left
	while [ $i -lt 20 ] && group_alive "$g"; do
		kill -0 "$g" 2>/dev/null || { wait "$g"; } 2>/dev/null   # a dead-but-unreaped leader keeps the group "alive"
		sleep 0.25; i=$((i + 1))
	done
	kill -KILL -- "-$g" 2>/dev/null
	{ wait "$g"; } 2>/dev/null
	return 0
}
cleanup() {
	[ "$CLEANED" = 1 ] && return
	CLEANED=1
	if [ -n "$WD" ]; then kill -KILL -- "-$WD" 2>/dev/null; { wait "$WD"; } 2>/dev/null; fi
	[ -n "$HPID" ] && stop_group "$HPID"
	cp -R "$CWD"/. "$OUT/work/" 2>/dev/null
	rm -rf "$CWD"
}
on_signal() { cleanup; echo "external_eval: interrupted ($1)" >&2; exit 130; }
trap 'on_signal INT' INT
trap 'on_signal TERM' TERM
trap 'on_signal HUP' HUP
trap cleanup EXIT

# --- run the harness ---------------------------------------------------------
echo "external_eval: $HARNESS on $SCENARIO_ID -> $OUT" >&2
START=$(date +%s)
( cd "$CWD" && exec "${CMD[@]}" >"$OUT/harness.stdout" 2>"$OUT/harness.stderr" ) &
HPID=$!
# Timeout watchdog: its own group; kills the harness's whole group.  Detached from our stdout so a
# pipe reader is not held open by its sleep.
( sleep "$TIMEOUT"; : >"$OUT/.timed_out"; kill -TERM -- "-$HPID" 2>/dev/null; sleep 5; kill -KILL -- "-$HPID" 2>/dev/null ) >/dev/null 2>&1 &
WD=$!
wait "$HPID"; HRC=$?
[ -e "$OUT/.timed_out" ] && TIMED_OUT=1
# The harness is gone; give its `rise mcp` child a moment to see EOF and write its summary, then sweep.
i=0; while [ $i -lt 12 ] && group_alive "$HPID"; do sleep 0.25; i=$((i + 1)); done
cleanup
WALL=$(( $(date +%s) - START ))
echo "external_eval: harness exited rc=$HRC after ${WALL}s$([ "$TIMED_OUT" = 1 ] && echo ' (TIMED OUT)')" >&2

# --- collect RISE's own record and grade -------------------------------------
TRAJ="$(ls -t "$OUT"/rise/mcp-*.trajectory.jsonl 2>/dev/null | head -1)"
SIDE="${TRAJ%.trajectory.jsonl}.scene.RISEscene"
if [ -z "$TRAJ" ]; then
	echo "external_eval: RISE recorded no session; the harness never started or never reached the rise server (see $OUT/harness.stderr)" >&2
	[ "$TIMED_OUT" = 1 ] && exit 3
	exit 5
fi
GRADE_ARGS=("$SCENARIO"); [ -f "$SIDE" ] && GRADE_ARGS+=("$SIDE")
RISE_MEDIA_PATH="$REPO/" "$RISE" --agent-eval-grade "${GRADE_ARGS[@]}" --trajectory "$TRAJ" >"$OUT/grade.json" 2>"$OUT/grade.txt"
GRC=$?
python3 -I "$REPO/tools/trajectory_census.py" "$TRAJ" >"$OUT/census.txt" 2>&1

python3 -I - "$OUT" "$HARNESS" "$SCENARIO_ID" "$TRAJ" "$HRC" "$WALL" "$GRC" "$TIMED_OUT" <<'PY'
import json, os, sys
out, harness, sid, traj, hrc, wall, grc, timed_out = sys.argv[1:9]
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
def load(name):
    try:
        return json.load(open(os.path.join(out, name)))
    except (OSError, ValueError):
        return None
grade = load("grade.json")
cmd = load("harness-command.json")
try:
    prompt = open(os.path.join(out, "prompt.txt")).read()
except OSError:
    prompt = None
summary = {
    "harness": harness, "scenario": sid, "client": client, "harnessExit": int(hrc), "timedOut": timed_out == "1",
    "wallSeconds": int(wall), "toolCalls": tools, "toolErrors": errors, "responseBytes": bytes_, "toolHistogram": names,
    "gradeExit": int(grc),
    "allPassed": grade.get("allPassed") if grade else None,
    "checkpointFraction": grade.get("checkpointFraction") if grade else None,
    "notApplicable": grade.get("notApplicable") if grade else None,
    "gradeNote": grade.get("note") if grade else None,
    "harnessCommand": cmd,          # exact flags + isolation mode (prompt shown as <prompt>)
    "prompt": prompt,               # sent as ONE message; RISE records no user turn (see EXTERNAL_HARNESS.md)
}
json.dump(summary, open(os.path.join(out, "summary.json"), "w"), indent=2)
print(json.dumps({k: v for k, v in summary.items() if k not in ("harnessCommand", "prompt")}))
PY
echo "external_eval: grade.json, grade.txt, census.txt, summary.json in $OUT" >&2
[ "$TIMED_OUT" = 1 ] && exit 3
[ "$HRC" != 0 ] && exit 4
exit $GRC
