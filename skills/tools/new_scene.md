# new_scene
> hook: Create a new scene file from the empty starter under the project root and switch to it.

Full reference for the `new_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Headless sessions (`rise mcp --scene <file>` or `rise mcp --new <file>`, at commit autonomy) and a RISE window under Full control. Creates `path`, relative to the project root, from the empty starter (a shader, a path-tracing rasterizer, a film and a camera; no objects, lights or environment), then switches this session to the new file. The project root stays the same; the new file's directory becomes the scene directory a relative simulation `cache` resolves against.

`path` must end in `.RISEscene` and must not exist: no `..`, no `~`, no symbolic link below the root; absolute only in a window (below). Missing directories are created. The open scene must have no unsaved changes (call `save_scene` first), unless `discardUnsaved:true` drops them (headless only).

In a RISE window (Full control) the window opens the new file, as `open_scene` does, and the same rules hold: refused while the window has unsaved changes (there is no `discardUnsaved`; RISE never discards the user's work for a harness, so call `save_scene` or ask the user), retriable while it is busy (a render, a dialog, the user's playback or gesture). Nothing is written before the window accepts. It also works in an empty window (see `open_scene`). In a window `path` may be absolute: outside the project root (or with no root) the user is asked to allow its folder first, exactly as for `open_scene` (`status:"awaiting_approval"`, then `"declined"` or the call goes on). The folder must exist; to create the scene in a new subfolder, pass `root` naming an existing folder that contains it (missing directories below it are created once allowed). The call waits for the window to load the file and answers `{ok, status:"created", path, headVersion, message}` (or `load_failed`, or `opening` if loading takes over 60 s: poll `app_state` until its `scene.path` is the file); this session moves to the new scene (see `open_scene`).

The new scene has a NEW `headVersion` (a new uuid). Re-read it with `read_document` before editing, and pass the new version as `baseHeadVersion`.

Headless returns `{ok, path, root, headVersion, message}`; `ok:false` is a refusal (nothing was created and the open scene is unchanged).

To start a session on a new file in the first place, launch the server with `rise mcp --new <file> [--root <dir>]`.

## Parameters

- `path` (string): REQUIRED new `.RISEscene` path RELATIVE to the project root; must not exist. In a window it may be absolute (see above).
- `template` (string): OPTIONAL, headless only: starter template; the only one is `"empty"` (the default).
- `discardUnsaved` (boolean): OPTIONAL, headless only, default false: switch even though the open scene has unsaved changes.
- `root` (string): OPTIONAL, window only: an absolute folder that contains an absolute `path`, to ask the user for instead of the scene's own folder.
