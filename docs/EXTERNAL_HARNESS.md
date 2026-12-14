# Connecting an external harness to RISE

Status: doc 92 slices S1-S14 and doc 93 slices P1-P6 are on master; doc 94 slices Q1 (`app_state`,
`read_log`), Q2 (`open_scene`, `new_scene`, `close_scene` in the window), Q3 (`undo`, `redo`) and Q4 (`timeline`) are
built; Q4, Q5 (`view`, `select`) and Q7 (`graph`) are pending review. The `tools/list` sizes in section 7 are the gate in
`AgentMcpAdapterTest` at Q5 merged with Q4; the rest was measured on `rise mcp --new` at the P6
build of doc 93. A connected
harness that commits (Headless, or the GUI under Full control) can do everything the in-app chat agent
can; the one list of exceptions is in `AgentMcpAdapterTest` [P6]. Everything
harness-specific (Claude Code, Codex CLI, Gemini CLI flags, config keys, file paths) is marked
**verify against the harness's current docs**: those tools change quickly and only the Claude Code
`claude mcp add --help` text was checked here (v2.1.337).

Design and rationale: [agentic-redesign/92-external-harness-surface.md](agentic-redesign/92-external-harness-surface.md)
and, for the parity with the in-app agent, [agentic-redesign/93-external-harness-parity.md](agentic-redesign/93-external-harness-parity.md).
A harness that has just connected should read `read_skill{name:"working-with-rise"}` first (section 7).

## 1. What this is

`rise mcp` makes the RISE binary a local [MCP](https://modelcontextprotocol.io) server. Any
local harness (Claude Code, Codex CLI, Gemini CLI, ...) can read and edit a `.RISEscene`,
validate it and render previews through RISE's typed verbs, using **the harness's own model and
token quota**. RISE needs no API key for this. There are two ways in:

- **Headless**: `rise mcp --scene <file>`. RISE loads the file itself. No GUI needed.
- **GUI-attached**: `rise mcp` with no `--scene` finds a running RISE-GUI window and proxies
  to it, so the harness edits the scene you are looking at.

## 2. Quick start: Claude Code

```sh
# GUI-attached (the app's Harness access panel shows this exact command, with a copy button):
claude mcp add -s user rise -- "/Applications/RISE-GUI.app/Contents/MacOS/rise" mcp
# Headless, project scope:
claude mcp add -s project rise -- /path/to/rise mcp --scene /path/to/scene.RISEscene
```

`claude mcp add [options] <name> <commandOrUrl> [args...]`; `-s/--scope` takes `local`, `user`
or `project`; `--` separates RISE's own flags (checked with `claude mcp add --help`, 2.1.337).
The app panel's command uses the default (local) scope; add `-s user` to make it global.

- **The CLI may not be on PATH.** The Claude desktop app bundles its own at
  `~/Library/Application Support/Claude/claude-code/<version>/<hash>/claude.app/Contents/MacOS/claude`.
  Call it by full path, or symlink it. `which claude` finding nothing is normal.
- **Desktop app, Code tab.** The same registration applies to sessions started in that folder.
  MCP servers attach at **session start**: add the server, then start a new session.
- **Approvals.** Allow the whole server as `mcp__rise`, or list explicit tool names
  (`mcp__rise__read_document`, ...). Do not rely on prefix globs such as `mcp__rise__read_*`.
  **Verify against current docs.**
- Check: ask "what's in my scene?". With RISE closed you get "No RISE window is serving harness
  access". That is the expected waiting-mode answer (section 6).

The embedded CLI lives at `RISE-GUI.app/Contents/MacOS/rise`. A source build has it at
`bin/rise`.

## 3. Quick start: Codex CLI and Gemini CLI

Both are **verify against current docs**; these are the shapes doc 92 plans, not tested here.

Codex (`~/.codex/config.toml`):

```toml
[mcp_servers.rise]
command = "/Applications/RISE-GUI.app/Contents/MacOS/rise"
args = ["mcp"]            # headless: ["mcp", "--scene", "/path/to/scene.RISEscene"]
tool_timeout_sec = 120
```

Gemini (`settings.json`, `mcpServers`):

```json
{ "mcpServers": { "rise": {
    "command": "/Applications/RISE-GUI.app/Contents/MacOS/rise",
    "args": ["mcp"],
    "timeout": 600000 } } }
```

- Gemini: `includeTools` / `excludeTools` **hide** tools; they do not approve them. `trust: true`
  is the auto-approve switch. Do not set `trust` unless you mean it.
- Codex: confirmations follow Codex's own approval settings.
- Direct HTTP (advanced, any harness that speaks MCP over HTTP): see section 4.

## 4. Headless vs GUI-attached

| | Headless | GUI, Review |
|---|---|---|
| Command | `rise mcp --scene <file> [--read-only] [--root <dir>]`, or `rise mcp --new <file> [--root <dir>]` | `rise mcp [--pid <n>] [--match <substr>]` |
| Whose scene | An in-memory document loaded from the file (`--new` creates the file from the empty starter first; it must not exist) | The open window's document |
| Edits | Committed at once (`--read-only` refuses them) | Staged as proposals you approve in the app |
| Needs | Just the binary | RISE-GUI running, Settings, Harness access = Review (or Full, section 5) |
| Save | `save_scene` (in place, or `copyTo` a new file under the project root); `new_scene` switches to a new file | You save in the app |

Window selection: with several RISE windows serving access, `--match <substr>` matches the open
scene path, `--pid <n>` matches the process; with neither, the newest window wins. `--pid` and
`--match` do not combine with `--scene`.

**Saving (doc 92 S10).** The project root is the scene's directory, or `--root <dir>` (the scene
must be inside it); there is never a working-directory default. `--root` WIDENS the jail: every
directory under it becomes writable to `copyTo` / `new_scene` (new files only) and to the
`rendered/` / `caches/` output rule. The root is that directory, not its name: if it is moved or
replaced while a session is open, saves, image reads, simulation bakes and render-job deliveries are refused until
it is back or the scene is reopened. Point it at the project directory, never at your home folder
or a directory that holds unrelated work.

- `save_scene{}` rewrites the open scene's own file, the only existing file a harness may
  overwrite. Before an in-place save, the previous file is copied to a NEW backup, `<scene>.harness-bak`
  or `<scene>.harness-bak.1` ... `.32` when that name is taken (an older backup is never replaced).
  This happens on the session's first save, and again whenever the file no longer holds what the
  harness last wrote, for example after you saved your own work in the window. The save is refused
  if no backup can be made.
- `save_scene{copyTo:"variants/gold.RISEscene"}` writes a NEW file at that path relative to the
  root. ASCII names only. No absolute paths, no `..` or `~`, no symlinks below the root, no hidden (`.`) components,
  no `.harness-bak` in any component, no directory named like an output file, `.RISEscene` only;
  missing directories are created (only once the call is otherwise accepted). It never overwrites anything (a repeated `copyTo` is refused), and the
  open scene keeps its path and unsaved state.
- `baseHeadVersion` makes either form answer `status:"conflict"` instead of saving a newer head.
- A save only writes a document whose output locations (render `pattern`, simulation `cache`,
  radiometric prefixes) the scene already had when the session started, or that lie inside the
  root's `rendered/` or `caches/`.
- `new_scene{path}` creates a new scene from the empty starter under the root and switches to it.
  Headless, it is refused while there are unsaved changes, unless you pass `discardUnsaved:true`.
  In a window under Full control the window opens it, and unsaved changes always refuse it (below).
- `--new <file>` creates the file on the first tool call. A second launch with the same `--new`
  refuses, because the file exists; relaunch with `--scene` to keep working on it.

Posture per class (doc 92 section 3.2, as built):

| | Headless | GUI Review | GUI Full (S9) |
|---|---|---|---|
| Authority | Owner, Commit | External, Propose | Owner, Commit |
| Mutations | commit; `revert_to_revision` backs out | the propose-safe verbs stage, you approve; other mutators hidden | commit through the app's undo |
| `list_proposals` / `resolve_proposal` | hidden | shown / hidden | hidden |
| `save_scene` / `new_scene` (S10) | both (Commit; listed with a refusal note at Read) | hidden | both (`copyTo` never re-roots the window; `new_scene` opens the file in the window, no `discardUnsaved`) |
| `open_scene` / `close_scene` (doc 94 Q2) | hidden (a headless session is bound to its file; `new_scene` is its one re-target) | hidden | shown |
| `render_job_*` (S11) | all four | hidden | all four (the scene needs a project root) |
| `set_reference_image`, `compare_to_reference`, `imagine_scene` (doc 93 P3) | yes, at every autonomy | hidden | yes (the scene needs a project root) |
| `sim_bake` (S7; from the saved scene, only into the root's `caches/`) | shown | hidden | shown |
| `sim_cancel` (only bakes this session started) | shown | hidden | shown |
| `sim_live_start` / `sim_live_stop` / `sim_seek` (doc 93 P5; never the user's playback) | shown (answer `supported:false`) | hidden | shown |
| `sim_live_start{reset, record}` (doc 94 Q6: the panel's Reset and Record) | not listed (-32602) | hidden | shown |
| `render_job_start{frames, region}`, `sim_bake{resume}` (doc 94 Q6) | yes | hidden | yes |
| `read_viewport` | `no_controller` | yes | yes |
| `build_element`, `light_scene`, `populate_scene`, `environment_scene`, `frame_scene` (doc 93 P2) | yes at Commit and at Read (refused there) | hidden | yes |
| `file_build_plan`, `finish_element`, `reopen_element`, `place_element` (doc 93 P4) | yes at Commit and at Read | hidden | yes |
| `viewportCamera` / `renderCamera` / `sameView` in `render` and `read_viewport` (doc 93 P6) | none (no viewport) | yes | yes |
| `app_state`, `read_log` (doc 94 Q1) | yes, every posture (the scene part; no window) | hidden | yes |
| `undo`, `redo` of the window's shared history (doc 94 Q3) | hidden (`revert_to_revision`) | hidden | yes |
| `timeline` (play, pause, seek, stop any animation; doc 94 Q4) | hidden (no playhead) | hidden | yes |
| `graph` (check, connect, duplicate, delete a graph node with the canvas's checks; doc 94 Q7) | hidden (no controller, no canvas) | hidden | yes |
| `view`, `select`: the window's view and selection (doc 94 Q5) | hidden (no viewport; `render{camera}` looks elsewhere) | hidden | yes |
| Wait clamp | 25 s | 5 s | 5 s |

**The window's scene under Full control (doc 94 Q2).** `open_scene{path}` opens an existing
`.RISEscene` under the root in the window, as File > Open; `new_scene{path}` creates one from the
empty starter and opens it; `close_scene{}` is Clear Scene. All three:

- are refused while the window has unsaved changes (its scene, or unsaved text in its scene editor):
  RISE never discards your work for a harness and never shows you a prompt on its behalf. The harness
  is told to call `save_scene` or to ask you;
- are refused while the in-app chat holds an unsent message, an attachment or a proposal awaiting
  review (ask the user); a switch resets that chat as your own Open does;
- fail closed if the file the window READ is not the one checked under the root (a folder or the file
  replaced while it loaded, even if put back afterwards; RISE records the identity of the file it read
  the scene from, and reads only regular files): no harness session works on that scene, and the root
  does not move;
- are refused, retriable, while the window is busy: a production render, a dialog or sheet, your
  playback, scrub, drag or edit in progress, a live simulation run that is yours or another harness
  client's, a save, or RISE's own agent at work. A request the window does not answer within 5 s is
  dropped and nothing happens for it later;
- keep the project root: it stays the folder of the scene YOU opened (by identity), so a harness can
  go into a subfolder's scene and back, never above on its own. A scene you open, a Save As, or a
  folder you allow (below) sets the root again. After a Revoke the root is the shown scene's own folder;
- keep the calling client's session (same connection, a fresh session on the new scene: tickets,
  build plan, revisions and head of the old scene are gone, and an old `baseHeadVersion` is a
  conflict). Other harness clients are reset as on any scene switch. `rise mcp` adopts its own
  client's change without a reset;
- wait (up to 60 s) until the window has loaded the file, then answer the new `headVersion`
  (`status:"opened"` / `"created"`), or `load_failed`; a longer load answers `status:"opening"`
  (poll `app_state` until `scene.path` is the file). A Revoke or access change ends the wait at once;
- appear in the Harness activity list. A Revoke during or after one never reopens the old scene.

An empty window (after `close_scene`, or after your own Clear Scene) still takes `open_scene` and
`new_scene` (and `read_skill`, `read_log`, and `app_state`, which says what is shown and the root), rooted at the folder of the last scene you opened or saved as in
this run of the app. Before you have opened a scene, and after a Revoke, there is no such folder: a
path relative to the root is refused until you open one. `close_scene` in an empty window is refused.

**Root approval (doc 94 follow-up, 2026-12-12: "Harness asks, I approve").** A harness never picks its
own root: RISE runs outside the harness's sandbox, so a root it chose would let it write anywhere you
can. Instead, `open_scene` / `new_scene` with an ABSOLUTE `path` that the current root does not
contain (or with no root at all) ask YOU: RISE records one folder request (the scene's own folder, or
the harness's `root` argument, an existing absolute folder that contains the scene) and the call
answers at once `{ok:false, retriable:true, status:"awaiting_approval"}`. A banner under the window's
top bar names the harness (its label, quoted: the harness chose it; control and bidirectional
characters are shown escaped) and the full folder path, and offers Allow / Deny. Only you can answer
it; no MCP verb can.

- Allow pins that folder by identity as THE project root of the window: every connected harness with
  Full control may then open, create and write files under it (not only the one that asked), until a
  Revoke, quitting RISE, or a scene you open yourself. The asking harness's next identical call goes
  through the rules above (unsaved work is still refused). A folder moved or replaced after you
  allowed it is refused.
- Deny: the harness's next call for that folder answers `{ok:false, retriable:false,
  status:"declined"}` once, and the request is gone.
- One request at a time (another one is refused, retriable); it expires after 5 minutes; a Revoke,
  leaving Full control, quitting RISE, or the asking harness disconnecting clears it. `app_state` reports it as `rootRequest:
  {folder, label, state:"waiting"|"declined"}`.
- The filesystem root `/`, your home folder, any folder above it and any volume's mount point (such as
  `/System/Volumes/Data` or `/Volumes/<disk>`) are refused without asking, checked by identity so no
  other spelling of them gets through.

Other transports (same server, different flags):

```sh
rise --agent-stdio --mcp --agent-autonomy=read|propose|commit scene.RISEscene   # default read
rise --agent-http[=PORT] --agent-autonomy=commit scene.RISEscene
```

`--agent-http` binds `127.0.0.1` only and prints the port and a bearer token on **stderr**
(`rise --agent-http: listening on http://127.0.0.1:<port>/mcp`, then `Bearer token: ...`).
Every request needs `Authorization: Bearer <token>`; without it you get `401`. Claude Code takes
it with `--transport http <url> --header "Authorization: Bearer $TOKEN"`; Codex/Gemini have URL
plus header or bearer-env keys (**verify against current docs**). Over HTTP a long wait returns
after 5 s; call again.

## 5. Safety model

- **Loopback only.** The GUI endpoint and `--agent-http` listen on `127.0.0.1`. Nothing is
  reachable from another machine.
- **Token and discovery record.** The app writes a private (0600) record in a 0700 directory
  (`~/Library/Application Support/RISE/harness` on macOS; `RISE_HARNESS_DIR` overrides). It holds
  the port and a per-start token. `rise mcp` reads it, and sends an HMAC, never the token, and
  refuses a server that cannot prove (by `X-RISE-Proof`) that it is RISE. The token is never shown
  in the UI or put on a command line. A process running as you can read the record: this is
  same-user trust, not a boundary against your own account.
- **Off, Review, Full.** The setting is the **Harness access (MCP)** control in the app's
  settings panel (Off / Review / Full). It defaults to **Off**: no endpoint, no record.
  **Review** lets a harness read the scene and propose edits; only you approve them. **Full**
  lets it commit edits directly. Choosing Full the first time asks for a one-time confirmation
  (it is remembered; the choice persists across launches). While Full is on, each harness edit is
  one step on the window's undo stack (Cmd-Z undoes it), labelled with the client's name and the
  verb, and is listed under **Harness activity** in the panel. A pill in the top bar shows
  "<client> - full control" with a **Revoke** button. Switching to **Off** (or Revoke, which
  sets Off) is the revoke: no harness edit lands after it begins, the record is removed, every
  harness session is dropped, and render jobs the harness started are cancelled (queued ones
  end at once, running ones are interrupted and then killed). Simulation bakes the harness
  started stop at a checkpoint and can be resumed; one that has not stopped after 30 s is killed.
  Moving from Full to Review does the same. A live simulation the harness started stops, and the
  viewport shows the baked cache again; this also happens when its session ends or you open another
  scene. Once you press play, pause or stop, scrub, or use Live, Reset or Record, a live run is yours:
  no harness can stop or move it, and a revoke leaves it running. The app pausing playback for you, as it
  does when you start a production render or the in-app agent renders, counts as you: press Stop live in the
  Simulations panel to end that run. Quitting the app also asks them to stop, but nothing is
  left to kill one that does not, and after a crash or a force quit they keep running (within their
  limits, section 8) until you open the scene again, look at the Simulations panel, and revoke; that
  asks them to stop and does not kill them. Jobs and bakes started in the app or by a headless session
  are not touched, nor is a harness's bake once you ask for that bake yourself (a second RISE window
  with the same scene does not know that you did, and its revoke can still stop it at a checkpoint).
- **Path rule (S7).** A NEW output location a harness writes into scene text (a render
  `pattern`, a hyperspectral prefix, a simulation `cache`) must land strictly inside the project
  root's `rendered/` (file outputs) or `caches/` (simulation caches), with no `..` and no `~`;
  a cache directory must not exist yet or be empty (or already be a RISE cache). Anything else
  is refused at commit time with a message that says where to put it. Output paths already in
  the scene when the session started stay as they are and may be restored, but are not
  multiplied. In the GUI the root is the directory of the scene you opened (a scene the harness
  opens under it keeps it), so an **untitled scene has no root and every new output path is
  refused** until you save it.
- **What a harness can never do**, in any class (doc 92 section 3.2 retained list): run a shell, read or write arbitrary files,
  open a scene outside the project root or over your unsaved work in the GUI (Full control opens
  scenes under the root only, doc 94 Q2, and a folder outside it only after you allow it; Review none), use `ambient_light` or the frozen/deprecated chunk parameters,
  use `>` directives, pick a rasterizer outside the allowlist, or render above 256 px / 16 spp
  as a preview. Images go back once, as MCP image blocks, to the session that asked.

## 6. Troubleshooting

- **"No RISE window is serving harness access. Open RISE, then Settings -> Harness access."**
  Waiting mode: `rise mcp` is running, but no RISE-GUI is serving. Open the app, set Harness
  access to Review, and ask again; no harness restart is needed. If several windows exist, check
  `--pid`/`--match`. Headless needs no GUI: use `--scene`.
- **"the RISE session was reset (scene X); call read_document before editing".** The window
  switched scenes (or restarted) after your last read. Edits are refused until you call
  `read_document`. "RISE is switching scenes; retry in a moment" means the same, mid-switch.
- **"outcome unknown: RISE did not answer this <tool> call (it may or may not have applied);
  call read_document".** The connection dropped during a mutating call. `read_document` shows
  whether it applied. Reads are retried automatically.
- **"the process on RISE's port did not prove it is RISE".** Something else holds the port.
  Nothing was applied. Check RISE is running with Harness access on.
- **Large outputs / missing images.** `render` returns an image only if you pass
  `imageMaxEdge` (about 192), once, as an image block. A harness that drops image blocks sees
  only the numbers (there is no `imageFile` fallback; it is not built). Long guidance is
  not in `tools/list`: call `read_skill{name:"tool:<verb>"}` (section 7 covers paging).
- **Stderr noise.** Headless `rise mcp --scene` prints renderer log lines on stderr. stdout is
  protocol only. Do not merge them.
- **`RISE_MEDIA_PATH`.** Headless sessions warn `'RISE_MEDIA_PATH' is not set; some resources may
  not load` and the preview still rendered in testing, but scenes that reference textures or models
  need it. Set it in the harness's `env` (Claude Code: `-e RISE_MEDIA_PATH=/path/`). Proxy mode
  (`rise mcp` with no `--scene`) does not use it.
- **See what the harness sends.** `RISE_MCP_TRACE=1` makes each `initialize` log one line to
  stderr: `[rise mcp trace] initialize protocolVersion=... answered=... clientInfo=...
  capabilities=...` (never headers or tokens). Set it in the harness's `env` for the RISE process.
- **"Invalid params: unknown argument 'x' for <tool>. Closest valid name: 'y'."** The tool does not take
  that argument (RISE used to ignore it and run the call on the other inputs). Use the name it gives, or
  see `tools/list` for the valid ones; nothing was run.
- **Edits refused.** `rise mcp --scene --read-only` says "relaunch without --read-only";
  `--agent-stdio --mcp` (default Read) says "relaunch with --agent-autonomy=commit".

## 7. What you get on the wire

Measured at the doc 93 P6 build, headless unless noted:

- `initialize` negotiates `2025-06-18` or `2025-03-26` (an unknown client version is answered
  with the newest) and returns an `instructions` string (edit loop, posture, limits, and the pointer to
  the working guide), at most 1,200 bytes (1,184 headless at Commit). Capabilities
  are `{tools, resources, prompts}`; waiting mode also sets `tools.listChanged`.
- `tools/list` is compact and only lists what the class can call. With doc 94 Q1-Q5:

  | Class | Tools | Bytes | Gate |
  |---|---|---|---|
  | Headless, Commit (`rise mcp --scene`, `--new`) | 58 | 65,396 | 68,000 |
  | Headless, Read (`--read-only`; `--agent-stdio` default) | 58 | 66,353 | 68,000 |
  | Headless, Propose | 41 | 46,961 | 62,000 |
  | GUI Full | 66 | 72,755 | 80,000 |
  | GUI Review | 22 | 29,141 | 30,000 |

  At Read the edit verbs stay listed and are refused; Propose cannot stage headless, so it lists less.
  Every tool carries `readOnlyHint` / `destructiveHint`. Descriptions are at most 400 characters; the
  long form is `read_skill{name:"tool:<verb>"}`.
- **Arguments are strict (doc 93 P6).** An argument the tool's listed schema does not declare is refused
  with `-32602`, before anything runs: `validate{document}` (the real name is `text`) is refused,
  naming the argument, the closest valid name and the valid list, instead of validating the open scene.
  Keys inside `patches[]`, `elements[]`, `camera` and the other nested objects whose members the schema
  spells are checked the same way, with their path (`patches[0].valu`). The names come from the very
  schema `tools/list` serves for your class, so they cannot drift. An argument a class does not list
  (for example `render{async}`, or `render{target}` where no plan is offered) is refused too. `_meta` is
  accepted. The in-app agent keeps its old behaviour.
- Preview renders cap at 256 px / 16 spp; larger requests are clamped.

### The working guide: `read_skill{name:"working-with-rise"}`

The in-app agent's system prompt carries working rules that a harness never sees: how to co-edit with
the user, batching `read_schema`, which mutation path to take, what to verify with a render and what
not to, the build cadence, how to patch an unnamed chunk, and what to say afterwards.
`skills/agent/working-with-rise.md` (about 8 KB, with a short paragraph on the posture you have: Full and Commit apply, Review stages, Read refuses; an untitled scene has no project root) is those rules written for a harness: your own model,
subagents for the five passes, `save_scene`, render jobs, `sim_bake`, reference images. The
`instructions` string, the `rise_build_scene` prompt and the first line of the `read_skill` index all point
at it. It is external-only: the in-app skill index, and so the in-app system prompt, do not list it, and
`read_skill` there answers "unknown skill". It ships with the other skills (the GUI bundles the whole
`skills/` folder).

### Paging a large scene: `read_document`

A bare `read_document` on a scene over 36 KB returns no text: `truncated:true`, `totalBytes`,
`pieceCount`, a `kindSummary`, and **page 1 of an outline** (`{index,keyword,name,bytes}` per
piece). (Checked on a 76 KB scene: 58 pieces.) A *piece* is one chunk plus the comments and blank
lines before it, so the file header rides on piece 0 and pasted text keeps its comments. Strip
them before `insert_chunk`.

- `offset` (first piece), `limit` (max pieces per page; default: as many as fit).
- Each page carries `next:{offset,byteOffset,ifHeadVersion}`; pass all three back until `next` is
  absent. A piece bigger than a page comes in slices (`partial:true`), continued with `byteOffset`.
- `ifHeadVersion` makes a continuation fail with `status:"conflict"` ("document changed since
  page 1 ... restart from offset 0") if anything was edited between pages. Edits still use
  `baseHeadVersion` as before.
- `outline:true` with `offset` pages the outline; `kinds:["film"]` or `chunks:["name"]` select
  pieces (same paging).

### Passes your model answers: `build_element`, `light_scene`, `populate_scene`, `environment_scene`, `frame_scene`

In the app these five send a focused prompt to the user's provider. RISE never spends the user's API
key for a harness, so here they hand the prompt to you (Headless at Commit and GUI Full control):

1. Call the verb (`build_element{element, height, pieces?, construction?, notes?}`; the others take
   only `notes?`). You get `{needsCompletion:true, ticket, step, prompt, ...}`; nothing has changed.
2. Answer `prompt` in a fresh context. A subagent is best, and it can make the calls itself, so the
   prompt (3 to 55 KB) stays out of the main conversation. A long prompt comes in pages: call
   `{ticket, promptOffset: next.promptOffset}` until `next` is absent.
3. Call the verb again with `{ticket, completion}`. RISE checks the chunks exactly as it does in the
   app and inserts the good ones. `light_scene` asks twice (`sources`, then `build`).
4. If something was rejected, the response reports what landed and offers one optional `repair` step.
   Answer it, or fix the scene with ordinary edits. If someone else edited the scene meanwhile, the
   result says `documentMoved` and offers no repair: re-read first.

A ticket works once, for that verb and those arguments, while the document stays as it was: any edit
in between (yours or the user's) answers `refusal:"head_moved"` and you start again. A session keeps
its latest 4 tickets; they end with the session, with `new_scene`, and when access is revoked. In the
GUI each pass lands as ordinary labelled undo steps. Details: `read_skill{name:"tool:build_element"}`.

### Building in stages (optional): `file_build_plan`, `finish_element`, `reopen_element`, `place_element`

For a scene of several distinct things you can declare them first. It is bookkeeping, not a protocol: RISE
never refuses an edit because of a plan, or because there is none.

1. `file_build_plan{elements:[{element, pieces, construction, outline, view?, note?}]}`. The first element
   becomes active. The response gives each element's chunk-name prefix and root object, and an image of the
   outlines.
2. `build_element{element, height}` builds the active element (a hand-off, as above), or insert its chunks
   yourself. Chunks are recorded against it, and its objects hang under its root object.
3. `finish_element{}` returns what was recorded and a close-up of the element alone, and opens the next one.
   `reopen_element{element}` goes back to any element.
4. `place_element{element, position, scale?, orientation?}` moves the whole element, as one undo step.
5. With the elements done, insert the ground and any backdrop, then run the scene-wide passes: `light_scene`,
   `populate_scene`, `environment_scene`, `frame_scene`. What they add belongs to the scene, not to an element.

The plan belongs to your session. Filing again replaces it, and `file_build_plan{elements:[]}` ends it. The
user's edits and undo do not disturb it: chunks that left the scene are reported as `missingChunks`. It is gone
when the session is (`new_scene`, a scene switch, a change of access, a revoke). Hidden in Review. Details:
`read_skill{name:"tool:file_build_plan"}`.

### Skills: `read_skill`

No `name` returns the index (10 skills, the working guide first; the in-app index has 9). A skill over 36 KB (e.g. `procedural-textures`, 72 KB)
returns only `truncated:true` and a `sections` list of slugs. Fetch one with
`read_skill{name, section:"<slug>"}`. An unknown section is a -32602 error that lists the valid
slugs. Smaller skills come back whole.

### Resources and prompts

- `resources/list` (67 at Headless/Commit: 10 skills, 56 tool guides, 1 scene). `rise://skills/<name>` with an
  optional `#<section>`; `rise://tools/<verb>` for routable tools only (hidden verbs have no resource); `rise://scene/document` (JSON pages as above, plus `nextUri`,
  for example `rise://scene/document?offset=6&byteOffset=0&uuid=1&rev=1`). The scene resource says
  "no scene is loaded" until the headless session's first tool call. An unknown URI is -32602.
- `resources/templates/list`: `rise://skills/{name}` and `rise://scene/document{?offset,byteOffset}`.
- `prompts/list`: `rise_build_scene{description}` (the clean-room recipe) and `rise_review_render`.
  The build recipe is posture-aware: a session that commits is offered the plan and the five passes
  (and told that nothing enforces them); a read-only session is told not to edit and to hand back the
  plan (`--read-only` says "relaunch without --read-only"); a Propose session is told to stage and
  ask for approval. All of them start with the working guide.
- Harness caveat: a harness that auto-attaches every resource would defeat the compact
  `tools/list`. The smoke matrix checks this. Resource support varies by harness (**verify**).

### Reference and target images

A harness can give RISE two kinds of picture, both as PNG or JPEG files under the project root
(doc 93 P3). RISE never generates an image for a harness and never uses your provider key for one.

- **A reference to match.** `set_reference_image{name, path}`, then
  `compare_to_reference{reference: name}` returns the RMSE, per-channel and 3x3 grid differences,
  and a [render | reference | difference] picture. Up to 8 references; the same name replaces,
  `remove:true` drops one. A reference is kept at a long edge of at most 256 px, and the comparison
  renders at that size.
- **A target to aim at.** `imagine_scene{description, imagePath}` holds a picture the harness made
  with its own image tool. Every later full-frame production render that returns an image shows
  the target above the render. There is no score. Without `imagePath` the verb explains the steps.

Limits: 16 MiB and 4096x4096 pixels per file, not too long and narrow (under 16:1 for a
reference, 32:1 for a target); the type is decided by content. A file crafted to decode slowly is
refused (`too_complex`), so one image holds RISE for about a second at most. Over HTTP both verbs
count against the mutating-call rate limit. The path is relative
to the project root (an absolute one must lie under it), with no `..`, no `~`, no symbolic link
below the root and no extra hard links. An untitled scene has no root, so save it first. EXIF
rotation, colour profiles and transparency are ignored. A refusal is `ok:false` with a `reason`
category and never quotes the file. Both kinds belong to the session: they are dropped when the
client disconnects, on Revoke or any access change, when the window's scene is saved as another
file, and by `new_scene`. Neither touches the document or the undo stack, so both also work with
`--read-only`.

### Which camera: `renderCamera`, `viewportCamera`, `sameView` (GUI Review and Full)

Under a RISE window, a successful `render` also returns `renderCamera` (the camera the render used:
`source` is `scene`, `override`, `view` or `auto`), `viewportCamera` (the camera the window's viewport
shows now: `source` is `scene_camera`, `free_fly` or `named_view`, with `name` where it has one) and
`sameView`. `read_viewport` carries `viewportCamera`, read in the same moment as its pixels. A camera
is `{kind, location, lookat, up, fov?, optics?, cameraArgument}`. The pose is the effective one, the
user's orbit and roll included, and `cameraArgument` is it in the form `render{camera}` takes, so
passing it back draws the same picture (for an external session `camera` replaces the camera's orbit and
roll). `sameView` is true when kind, eye, viewing direction, up, fov and optics all agree. A headless
session has no viewport and none of these fields.

### What the user sees, and the shared history: `app_state`, `read_log`, `undo`, `redo` (doc 94)

`app_state{}` is one read of the window: the scene (`path`, `unsavedChanges`, `headVersion`), the
selection, the Edit menu's undo and redo labels, the timeline (range, playhead, playing, who owns
playback: `none`, `user`, `you` or another `harness`), the viewport (mode, x-ray, tool, panes and their
cameras, named views), the window's own render as its top bar shows it, recent files (inside the project
root by relative path, elsewhere by name only) and the notices on screen. `unavailable` names what was not
read and why (a render owns the scene; the window has not published yet). Headless it answers the scene
part and `window:{available:false}`. `unsavedReasons` says what is unsaved: `edits` to the scene, or `editorText`
(text typed in the scene editor and not applied), as the window's own close prompt asks. `read_log{since?, limit?}` returns the log drawer's lines (events,
warnings, errors) oldest first, with a `next` cursor to tail it.

Under Full control, `undo{}` and `redo{}` are the user's Cmd-Z and Shift-Cmd-Z on the SHARED history: a
harness may take back the user's step as well as its own, every step keeps its label, each call is in the
Harness activity list, and Shift-Cmd-Z brings back what a harness undid. They refuse, changing nothing,
while the user drags or scrubs, anything plays, a render owns the scene, there is nothing to step, or the step
would bring back an output location outside the project root; see
`read_skill{name:"tool:undo"}`. Revoke re-applies nothing: a step a harness undid waits on the redo stack.

### Driving the window (doc 94, Full control)

Under GUI Full control a harness can do what the user does at the window, except the user-only controls (the
Harness access mode, Revoke, Allow Full Control, approving proposals, provider keys, cancelling the user's own
render). By class, from `tools/list`:

| Class | Tools | Window verbs |
|---|---|---|
| GuiFull / Commit | 66 | `open_scene`, `close_scene` (refused with unsaved work), `undo`, `redo`, `timeline`, `view`, `select`, `graph`; plus `app_state`, `read_log`, `new_scene` |
| Headless / Commit | 58 | `app_state`, `read_log`, `new_scene` only (no window) |
| Headless / Read | 58 | the same, read-only |
| GuiReview / Propose | 22 | none |

`render_job_start{frames}` (animation) and `{region}`, `sim_bake{resume}` and live record / reset are parameters
of verbs both Headless and Full control have (the window's own jobs are Full control's). Each verb has a page:
`read_skill{name:"tool:<verb>"}`; `app_state` first says what the window holds. Sections below cover each.

### The timeline: `timeline` (doc 94 Q4)

Under Full control, `timeline{action}` is the window's transport for any animation (keyframes, baked
simulations, fire media), not only a harness's own live run: `seek {time}` (the same call as `sim_seek`),
`play {fps?, loop?}` (the Play button's rate unless `fps` is given; `loop` defaults to false), `pause`, and
`stop`, which ends the session's playback and live run and puts the playhead back where the user had it.
Every answer is the timeline after the call (`start`, `end`, `frames`, `time`, `playing`, `owner`,
`restoreTime`). Playback a harness starts is its session's until the user presses play or pause, drags the
playhead or uses Live, Reset or Record; playback the user started is never touched (`user_playing`, not
retriable: ask them). Nothing is an undo step. When the session ends (revoke, Review, Off, another scene,
DELETE, expiry) its playback stops and the playhead goes back where the user had it, unless the user moved it
since. A window's `render` and `render_job_start` render the moment the playhead shows (`job.sceneTime`);
headless they render the animation's start. See `read_skill{name:"tool:timeline"}`.
### Editing the graph: `graph` (doc 94 Q7, Full control)

Editing scene text skips what the Material Graph and Object Graph canvases check on every wire. `graph{action}`
runs the same gates and makes the same single undo step, labelled with the client (`claude-code: graph connect
mat.slot`) and listed in Harness activity. `check{target,slot,source}` asks whether the canvas would accept
`target.slot = source` and changes nothing; `connect` makes it; `duplicate{target}` forks a painter, function
or material next to the original; `delete{target,cascade?}` removes a node nothing uses (`cascade` also the
nodes only it uses, one undo step). Nodes are named; `category` / `sourceCategory` are needed only when a name
is declared as two kinds. A refusal (`illegal`, `cycle`, `shared`, `still_referenced`, `cascade_shared`,
`ambiguous`, `unresolved`, `conflict`, `busy`, ...) carries the canvas's own message and changes nothing.
GUI Full only: it needs the window's controller. `check` cannot see declaration order (a source declared after
its target is refused by `connect` at the derive). See `read_skill{name:"tool:graph"}`.

### Driving the view: `view`, `select` (doc 94 Q5, Full control)

`view{action, ...}` sets what a viewport pane shows with the user's own controls: `free_fly` (from what the
pane shows, or at `camera`, `render{camera}`'s form: a `viewportCamera.cameraArgument` fits as is),
`scene_camera` (back to the scene camera; `name` binds a pane other than 0 to a named scene camera),
`named_restore` (the same names `render{view}` takes), `home` / `set_home`, `axis` (`+x` ... `-z`), `mode`
(render mode and x-ray), and `named_capture` / `named_update` / `named_delete` / `named_promote`. `pane`
defaults to the primary pane. Each action takes only its own arguments (any other is `-32602`). An accepted
call answers the pane's `viewportCamera` (as `read_viewport` reports it) and `app_state`'s `viewport` block.
`select{category, name}` is an outliner pick (`camera`, `object`, `light`, `material`, `medium`, `painter`,
`geometry`, `simulation`; a camera pick makes it the active camera, as the outliner does); `select{}`
clears it, and `app_state` shows the selection at once.

- **Your view is lent, not given.** Before a harness's first change RISE keeps the user's view (each pane's
  camera and mode, x-ray, the home view, the active camera). When the last session that changed it ends
  (disconnect, Revoke, an access change), the window puts it back at its next half-second poll, part by
  part: a part you changed since the harness did is yours and stays.
- **Not undo steps.** View changes are not edits: nothing goes on the undo stack. The one exception is
  `named_promote` (a named view becomes a scene camera chunk): one undo step labelled with the client's
  name; Cmd-Z takes it back.
- **Your named views are yours.** A harness may restore or promote any named view, but update or delete
  only one a harness captured (named views are not saved and have no undo).
- **Never under your hand.** Refused, changing nothing, while you drag in the viewport (a gizmo too),
  scrub, or have an edit open, while a render owns the scene, or while a dialog is up. Each accepted call
  is in the Harness activity list (a run of view calls is one row) and restarts the viewport's
  refinement, as your own orbit does.
- **On your main thread.** The change runs on the window's main thread, the thread your own view controls
  use: the harness waits at most 5 s for the window to take it, and a Revoke, access change or scene switch
  abandons a waiting request at once. See `read_skill{name:"tool:view"}`.

### Measuring a harness

RISE can record an external harness's session from its own side and grade the result with the
existing eval scenarios (doc 92 S14). Nothing here runs a model of RISE's own, and the harness
needs no cooperation.

- **`rise mcp --scene <file> --trajectory-dir <dir>`** (or `RISE_MCP_TRAJECTORY_DIR=<dir>`;
  headless only) writes two files per session into `<dir>`: `mcp-<id>.trajectory.jsonl` in the
  ordinary trajectory schema (a `session` record carrying the `initialize` `clientInfo`, one
  `tool` record per `tools/call` with args, result, latency, head revision, error flag and
  `mcp.response_bytes`, a `document_snapshot` of the final scene and a `summary`), and
  `mcp-<id>.scene.RISEscene`, the scene rewritten atomically (temp file + rename) on every head advance (so it survives a harness
  that kills the server). Base64 runs (PNGs) are elided, and the usual key redaction applies; the
  bearer token and HMAC material never reach this code (they live in the HTTP transport's headers).
  There is no model text in it: RISE never sees the model's words.
  `tools/trajectory_census.py <trajectory>` reads it unchanged.
- **`rise --agent-eval-grade <scenario.json> [<scene>] [--trajectory <jsonl>]`** grades a final
  scene against the scenario's checkpoints (the same checker `--agent-eval` uses): `document`,
  `untouched`, `render`, `objectmap`, `diagnostics`, `proposal` and `trajectory` checkpoints grade;
  `finalText` is reported as `n/a`, and so is every trajectory field that needs an LLM or a user
  turn (`maxLlmCalls`, `terminalStatus`, `toolCallAfterUserTurn`, `askUser*`): they are listed in
  `notApplicable` (`<i>:trajectory.<field>`), a checkpoint with only such fields is n/a as a whole,
  and one that mixes them with real fields (`maxToolCalls`, `requiredToolInOrder`, ...) is scored on
  the real ones. With no scene file it takes the trajectory's last `document_snapshot`, else its last
  complete `read_document` (not outdated by a later successful edit). A scene file that is missing,
  corrupt or unparseable falls back the same way and the output carries a `note`. One JSON object on
  stdout; exit 0 = all graded checkpoints passed, 1 = some failed, 2 = could not grade.
- **No user turns are recorded.** The script sends every scenario prompt as one message, so RISE sees
  no turn boundaries; writing a synthetic `user` record would make `toolCallAfterUserTurn` pass
  trivially and say nothing true. The prompt is kept in `prompt.txt` and `summary.json` instead.
- **`tools/external_eval.sh <claude|codex|gemini> <scenario.json>`** (owner-run; it spends the
  harness's own quota and RISE never calls a provider) ties these together: it copies the scenario's
  scene, writes the harness's MCP config, runs the harness once non-interactively, grades and runs the
  census, leaving `grade.json`, `census.txt` and `summary.json` (with the exact harness flags, the
  isolation mode and the prompt) under `evals/runs/external/` (mode 700). Exit codes: 0 graded and
  passed, 1 graded and failed, 2 could not grade, 3 harness timed out, 4 harness exited non-zero,
  5 RISE recorded no session, 64 usage, 130 interrupted. The harness and its `rise mcp` child run in
  their own process group, killed (TERM, then KILL after 5 s) on timeout, Ctrl-C or exit.
  The harness's cwd is a fresh temp dir outside the repo. For Claude Code `--isolation basic`
  (default: `--setting-sources local --disable-slash-commands`, hooks and auto-memory off via
  `--settings`), `safe` (adds `--safe-mode`; its help lists MCP servers among what it disables, so
  check rise still appears) or `bare` (needs `ANTHROPIC_API_KEY`). **Not isolatable by flag:** in
  `basic`, `~/.claude/CLAUDE.md` may still load; Codex's and Gemini's own `~/.codex` / `~/.gemini`
  configuration is not isolated.
  `claude` may not be on PATH; pass `--claude-bin` (the desktop copy is under
  `~/Library/Application Support/Claude/claude-code/<ver>/<hash>/claude.app/Contents/MacOS/claude`).
  Claude Code's flags were checked against v2.1.337; the Codex and Gemini invocations are **verify
  against current docs**. `--dry-run` writes the config and prints the command.

Because a headless session is in-memory, the scenario's scene is copied and the original is never
modified. Scenarios that attach images or need `propose` autonomy cannot run this way.

### Stress test: `tools/harness_stress.py`

`tools/harness_stress.py <path-to-rise>` (Python standard library only; about 5 seconds) starts `rise mcp
--new` in a temporary project and drives it as a harness would, asserting on every result: the
instructions and `tools/list` budgets, the guide first in the index, the strict-argument refusal,
`app_state` and `read_log` headless (and no `undo` / `redo` there), a `file_build_plan`, a `build_element` hand-off whose answer holds a forbidden light, a wrong prefix and an
unresolved material, `finish_element` and `place_element`, `frame_scene`, `light_scene` (two steps) and
`populate_scene` by hand-off, a render, a small cloth that is saved and baked, a render job with an edit
made while it runs, a stale base, a stale ticket, paths outside the root, and a revert. It checks that
stdout carries only JSON, prints a timing table and exits 0 only if every assertion held (1 on a failed
assertion, 2 if the server died). Run it against a fresh build before connecting a real harness.

## 8. Render jobs and not-built items

Production render jobs (S11) render a snapshot of the scene's current head in a separate `rise`
process at real size and sample count, so a long render neither blocks the endpoint nor trips
the harness's tool timeout. Available in Headless and GUI Full; hidden in GUI Review.

- `render_job_start{width?, height?, samples?, format?, output?, pixelSampleBudget?, timeLimitSeconds?}`
  returns `{ok, jobId}` at once. `width` and `height` (16-8192) come as a pair; omit both for the
  scene's film. `samples` is 1-16384. `format` is `png` (default), `exr`, `hdr` or `tif`.
  `output` is a new file name under `rendered/`; the default is `rendered/<scene>-<jobId>.<ext>`
  and nothing is ever overwritten. `pixelSampleBudget` caps width x height x effective samples
  (default 2^30, max 2^34); `timeLimitSeconds` defaults to 7200 (2 h), max 86400. One job runs per
  scene, at most 4 are queued or running, and a job's directory is capped at 8 GiB.
- **Animation and region jobs (doc 94 Q6).** `frames:{start?, end?, step?}` renders frames of the scene's
  active animation, as the window's Render Animation: one file per frame, `<name>NNNN.<ext>` (by default
  in a folder per job, `rendered/<scene>-<jobId>/frameNNNN.png`), each at its own scene time; `job.frames`
  reports `done` of `total`. The budget and the time limit cover the whole range. No movie file: the
  window's movie writer is not available out of process, so assemble the frames yourself.
  `region:{x, y, w, h}` renders film pixels of one frame, as Render Region, the rest left empty; refused
  for a rasterizer that ignores regions (MLT). Not both in one job. A delivery of many frames checks every
  target before it copies any.
- `render_job_status{jobId?}` (omit `jobId` to list), `render_job_wait{jobId, timeoutMs?}`
  (bounded by the session's wait cap: 25 s headless, 5 s GUI) and `render_job_cancel{jobId}`.
  States: queued, running, cancelling, finished, failed, cancelled. A finished job reports its
  `outputs` and carries a preview image of at most 512 px (an image block, never the full image).
- A session sees, waits on and cancels only the jobs it started. A closed MCP session does not
  cancel its jobs; revoking Full control does (section 5). Quitting the app kills every job.
- The worker never writes under your project: it renders into a private per-user job directory
  and RISE copies the result into `<root>/rendered/`. The scene needs a project root, so an
  untitled scene is refused. Start is also refused while any simulation in the scene is not
  baked and current: `save_scene`, `sim_bake`, `sim_wait`, then start the job. (A very large
  simulation that `sim_list` calls `unchecked` is checked by the job itself, which fails if its
  cache is not current.) `sim_bake` runs
  from the saved file and writes only inside `<root>/caches/`. A simulation whose cache is
  elsewhere, or that names no `cache`, is refused until you set `cache caches/<name>` on it or
  bake it in the app.
- **A harness can replace your bakes inside `<root>/caches/`.** `sim_bake` with `force`, or after a
  parameter changed, rebakes the cache the scene names, whoever made it. Keep a bake you want to keep
  outside `caches/`.
- Harness bakes are limited: four active for all harness sessions together, yours start first, and each stops at a
  checkpoint after 6 hours or 32 GiB. Your own bakes have no such limits.
- **Resume (doc 94 Q6).** `sim_bake{simulation, resume:true}` is the panel's Resume: it only continues a
  partial cache of the current key (never rebakes), under the same rules as a harness bake (saved file,
  `<root>/caches/` only, the limits), and is refused for a simulation that bakes only in a coupled run.
  The worker checks the cache again before it appends and fails, writing nothing, if it is not that.
- Live simulation (Full only): one harness live run at a time, interactive simulations only, and only ones
  that set up in about 2 s and stay under 1 GiB (it stops when its frames reach that; what it has can
  still be played). An edit of the simulation, yours or the harness's, stops a
  harness's run; other edits leave it playing. When it ends, the playhead goes back to where you had it. A harness
  cannot start, stop or seek while you play or scrub the timeline or have a live run of your own. With
  nothing playing, `sim_seek` moves the playhead you see. Starts, stops and seeks are in the Harness
  activity list (a run of seeks is one line) and are not undo steps: there is nothing to undo.
  `sim_live_start{reset:true}` restarts the harness's own run from its first frame (the panel's Reset);
  `record:true` also writes its frames to the simulation's cache (the panel's Record), only inside
  `<root>/caches/` and replacing what is there, within the same 1 GiB limit (it stops there, the cache
  partial). Neither reaches a run you started or took over, and both keep the timeline's playhead lease:
  when the run ends the playhead goes back where you had it.
- Timeline (Full only, doc 94 Q4): a harness can play, pause and seek any animation with `timeline`. Your
  transport shows its playback; pressing play or pause, or dragging the playhead, makes it yours, and the
  harness can then no longer stop or move it. When its session ends, its playback stops and the playhead goes
  back where you had it, unless you moved it in between. Nothing of it is an undo step.
- Not built: `rise mcp --print-http-config`; use the `--agent-http` stderr banner.

## 9. Smoke-test matrix (to fill in)

Record the harness version, transport and result for each cell. `pass` / `fail` / `n/a`, with a
note for anything odd.

| Check | Claude Code (ver) | Codex CLI (ver) | Gemini CLI (ver) |
|---|---|---|---|
| Connect, headless (`--scene`) | | | |
| Connect, GUI-attached | | | |
| Direct HTTP | | | |
| `initialize` trace (`RISE_MCP_TRACE=1`) | | | |
| `tools/list` count / bytes seen | | | |
| Resources attached or ignored (no auto-attach flood) | | | |
| `read_document` paging on a >36 KB scene | | | |
| Image block visible after `render{imageMaxEdge}` | | | |
| Review: stage a proposal, approve in app | | | |
| "No RISE window" with app closed | | | |
| Scene switch gives the reset error | | | |
| Full control: commit and undo | | | |
| `save_scene` | | | |
| Render job; revoke cancels it | | | |
| `tools/harness_stress.py <rise>` exits 0 (any binary: source build or app bundle) | | | |
| Read `working-with-rise` first; an argument typo answers -32602 and the harness corrects it | | | |
