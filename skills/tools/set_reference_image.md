# set_reference_image
> hook: Register, replace or drop a named reference picture (a PNG or JPEG under the project root) for compare_to_reference.

Full reference for the `set_reference_image` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Gives this session a named picture that `compare_to_reference` can measure your render against. Use it when the user hands you a photo or a target frame to match: save the file under the project root, register it, then compare. Only external MCP sessions with a project root have it (a headless `rise mcp` session, or a RISE window's full-control session). A review session does not.

- **Which files.** PNG or JPEG, decided by content, not by extension. At most 16 MiB and 4096x4096 pixels' worth of image, each edge at least 16 pixels, and the long edge less than 16 times the short one. A file built to take an unreasonable time to decode (far more scans or compressed data than its picture needs) is refused as `too_complex`; saving it again from any ordinary program fixes that. An EXIF rotation and an embedded colour profile are ignored, and transparency is dropped, so rotate, convert to sRGB and flatten first if that matters.
- **Where they may be.** Under the project root: the open scene's directory, or the `--root` the server was launched with. Give the path relative to it. An absolute path works only if it lies under the root. There is no `..` and no `~`, and no symbolic link is followed anywhere below the root. A file with more than one hard link is refused: copy it. An untitled scene has no root; save the scene first. The root is the directory the session started with: if it is moved or replaced while you work, reads and saves are refused until it is back.
- **What is kept.** A copy, reduced so its long edge is at most 256 pixels (the size previews render at). `compare_to_reference` renders your scene at exactly that size, so give the scene's film the same aspect ratio as the picture. Editing or deleting the file later changes nothing; call this again with the same `name` to replace the reference.
- **How many.** Up to 8 at once. `remove:true` with a `name` drops one.
- **How long.** For this session. Closing the client, revoking access, a save-as of the window's scene, and `new_scene` all drop every reference: register them again.

It changes nothing in the document: no chunk, no head version, no undo step.

Returns `{ok, status, name, width, height, sourceWidth, sourceHeight, references, message}`. `status` is `registered`, `replaced` or `removed`; `references` lists every registered name. `ok:false` is a refusal that changed nothing (a failed replacement keeps the earlier picture), with a `reason`:

- the path: `bad_path`, `outside_root`, `not_found`, `symlink`, `hard_link`, `not_a_file`, `too_large`, `unreadable`, `no_project_root`
- the picture: `not_an_image`, `bad_dimensions`, `too_complex`, `decode_failed`
- the set: `bad_name`, `too_many`, `unknown_name`

## Parameters

- `name` (string): REQUIRED. The handle you pass to `compare_to_reference` as `reference`: 1 to 64 letters, digits, `.`, `_` and `-`, starting with a letter or digit.
- `path` (string): The image file, relative to the project root. Required unless `remove` is true.
- `remove` (boolean): OPTIONAL. `true` drops the reference `name`; do not pass `path` with it.
