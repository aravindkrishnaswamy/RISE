# save_scene
> hook: Write the scene to disk: in place, or as a NEW file under the project root (copyTo).

Full reference for the `save_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Writes the current document to disk. Only external MCP sessions with a project root have it: a headless `rise mcp --scene/--new` session (at commit autonomy) and a RISE window's full-control session. A review (propose) session never sees it.

- **In place** (no `copyTo`): the open scene's own file is rewritten. It is the only existing file this tool ever overwrites. Before an in-place save, the file as it was is copied to a NEW backup beside it: `<scene>.harness-bak`, or `<scene>.harness-bak.1`, `.2`, ... when that name is taken (an older backup is never replaced). This happens on the session's first save and again whenever the file no longer holds what this session last wrote (for example, the user saved in between). If no backup can be made, the save is refused. A RISE window's in-place save is exactly a user save: the window's unsaved marker clears, and a file changed on disk since it was opened is refused rather than overwritten. An untitled window scene has no file and is refused; ask the user to save it.
- **copyTo**: the document is written as a NEW `.RISEscene` at that path, relative to the project root (the scene's directory, or the `--root` the server was launched with). ASCII names only. No absolute paths, no `..`, no `~`, no hidden (`.`-prefixed) component, no `.harness-bak` in any component, no directory named like an output file, and no symbolic link anywhere below the root; missing directories are created once the call is otherwise accepted. The file is created exclusively: if anything already exists there the save is refused, so calling it twice with the same path fails the second time. The open scene keeps its path and its unsaved state: copyTo never re-roots a RISE window.

The document written is the one this call read and checked: it may only carry output locations (render `pattern`, simulation `cache`, radiometric prefixes) that the scene already had when the session started, or that lie inside the project root's `rendered/` or `caches/`. A document that picked up any other output location (for example from an edit made outside this session) is refused; the user can save it from RISE.

Returns `{ok, status, path, copy, headVersion, backupPath?, backupCreated?, retriable, message}`. `status` is `saved`, `unchanged` (the file already holds these bytes) or `conflict` (the head is not `baseHeadVersion`, or it moved during the save; nothing was written: re-read and retry). `ok:false` is a refusal and `message` says why; `retriable:true` means a render or another save was in flight in the window, so the same call can work a moment later.

## Parameters

- `copyTo` (string): OPTIONAL new `.RISEscene` path RELATIVE to the project root (no `..`, no symlinks); must not exist.
- `baseHeadVersion` (object): OPTIONAL `{uuid,revision}`. When present, nothing is written unless it is the current head (`status:"conflict"`).
