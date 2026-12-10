# new_scene
> hook: Create a new scene file from the empty starter under the project root and switch to it.

Full reference for the `new_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Headless sessions only (`rise mcp --scene <file>` or `rise mcp --new <file>`, at commit autonomy). Creates `path`, relative to the project root, from the empty starter (a shader, a path-tracing rasterizer, a film and a camera; no objects, lights or environment), then switches this session to the new file. The project root stays the same; the new file's directory becomes the scene directory a relative simulation `cache` resolves against.

`path` must end in `.RISEscene` and must not exist: no absolute paths, no `..`, no `~`, no symbolic link below the root. Missing directories are created. The open scene must have no unsaved changes (call `save_scene` first), unless `discardUnsaved:true` drops them.

The new scene has a NEW `headVersion` (a new uuid). Re-read it with `read_document` before editing, and pass the new version as `baseHeadVersion`.

Returns `{ok, path, root, headVersion, message}`; `ok:false` is a refusal (nothing was created and the open scene is unchanged).

To start a session on a new file in the first place, launch the server with `rise mcp --new <file> [--root <dir>]`.

## Parameters

- `path` (string): REQUIRED new `.RISEscene` path RELATIVE to the project root; must not exist.
- `template` (string): OPTIONAL starter template; the only one is `"empty"` (the default).
- `discardUnsaved` (boolean): OPTIONAL, default false: switch even though the open scene has unsaved changes.
