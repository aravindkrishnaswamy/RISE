# Large Assets: Where The Big Models Live

**Status: current reference.** Some scenes use models that are too big, or not
licensed, for this public repository. Their master copies live in one shared
place, the owner's Google Drive, and each machine copies what it needs. Look
there before downloading an asset again or reporting it missing.

## Location

`My Drive/08 Tech & Renders/Development/RISE/Models/`

| Machine | Where My Drive is |
|---|---|
| Main Mac | `/Volumes/Big Store/Google Drive/` (full local mirror) |
| Another Mac with the Drive app | `~/Library/CloudStorage/GoogleDrive-<account>/My Drive/` |
| Windows with the Drive app | `G:\My Drive\` by default |

The folder is private. An agent without access to the owner's Drive cannot get
these files and should ask the owner.

## Contents

`Models/` mirrors `models/` in this repository: a file goes to the same relative
path here. `Models/SHA256SUMS` lists what is actually present.

| In `Models/` | What | Used by | State |
|---|---|---|---|
| `risemesh/internal/` | 18 meshes, 1.5 GB: `xyzrgb_statuette` (698 MB), `xyzrgb_dragon` (497 MB), `happy_buddha`, `roberto`, `dragon`, `armadillo` and smaller ones | `scenes/Internal/` (gitignored, so not in a clone) | there since 2026-12-22 |
| `gltf/NewSponza/<package>/` | Intel New Sponza: `main_sponza` (about 1.5 GB), `pkg_a_curtains`, `pkg_b_ivy`, `pkg_d_10k_candles` | `scenes/FeatureBased/Geometry/sponza_new*.RISEscene` | **not there yet** (2026-12-22) |

`models/risemesh/internal` and `models/gltf` are gitignored. Never commit these
files.

## Getting an asset

Set `DRIVE` to My Drive from the table above and run from the repository root.

Copy (any machine; copy only the subfolder you need):

```sh
ASSETS="$DRIVE/08 Tech & Renders/Development/RISE/Models"
mkdir -p models/risemesh/internal
rsync -a "$ASSETS/risemesh/internal/" models/risemesh/internal/
grep ' risemesh/internal/' "$ASSETS/SHA256SUMS" | (cd models && shasum -a 256 -c)
```

```powershell
robocopy "G:\My Drive\08 Tech & Renders\Development\RISE\Models\risemesh\internal" models\risemesh\internal /E
```

On the main Mac `models/risemesh/internal` is a symlink into the Drive mirror
instead of a copy. The files behind it ARE the masters: never write, convert or
delete through the link. Replace the link with a copy before changing a mesh or
timing asset loads, because the mirror is on a slower external drive.

Scenes find `models/...` paths through `RISE_MEDIA_PATH`. The tracked
`sponza_new*` scenes are the exception: they hold absolute Windows paths, so
render a copy whose `file` lines point at the package folders, for example
`models/gltf/NewSponza/main_sponza/NewSponza_Main_glTF_003.gltf`.

## Adding an asset

1. Put it in `Models/` at the path it should have under `models/`. For New Sponza,
   put each package's `.gltf`, `.bin` and `textures/` directly in its package
   folder, without the second nested folder Intel's archives unpack to.
2. Add its checksums from inside `Models/`, for example
   `find gltf/NewSponza/main_sponza -type f ! -name .DS_Store -exec shasum -a 256 {} + >> SHA256SUMS`.
3. Update the tables here and in `Models/README.md`, and check that the path is
   gitignored in this repository.
4. Wait for Drive to finish uploading before deleting any other copy.
