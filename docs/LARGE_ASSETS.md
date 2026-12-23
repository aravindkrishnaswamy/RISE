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
path here. `Models/SHA256SUMS` lists what is actually present. Next to it,
`Scenes/` mirrors `scenes/` and holds the scenes that need these models (see
[Scenes](#scenes)), and `Archives/` holds downloads that no scene uses yet (see
[Archives](#archives)).

| In `Models/` | What | Used by | State |
|---|---|---|---|
| `risemesh/internal/` | 18 meshes, 1.5 GB: `xyzrgb_statuette` (698 MB), `xyzrgb_dragon` (497 MB), `happy_buddha`, `roberto`, `dragon`, `armadillo` and smaller ones | `scenes/Internal/` (gitignored, so not in a clone) | there since 2026-12-22 |
| `gltf/NewSponza/<package>/` | Intel New Sponza, 165 files, 4.2 GB: `main_sponza` (2.9 GB), `pkg_a_curtains`, `pkg_b_ivy`, `pkg_d_10k_candles` | `scenes/FeatureBased/Geometry/sponza_new*.RISEscene` | there since 2026-12-22 |

Only the glTF form of New Sponza is stored: `.gltf`, `.bin`, `textures/` and
Intel's `credits_license.txt`. The FBX, USD and 3ds Max versions and Intel's
preview renders are not; get them from Intel's
[sample library](https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-processing-research/samples.html).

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
robocopy "G:\My Drive\08 Tech & Renders\Development\RISE\Models\gltf\NewSponza" models\gltf\NewSponza /E
```

`sponza_new` needs only `main_sponza`; the `_curtains`, `_ivy` and `_candles`
scenes need it plus their own package.

On the main Mac `models/risemesh/internal` is a symlink into the Drive mirror
instead of a copy. The files behind it ARE the masters: never write, convert or
delete through the link. Replace the link with a copy before changing a mesh or
timing asset loads, because the mirror is on a slower external drive.

Scenes find `models/...` paths through `RISE_MEDIA_PATH`, the repository root.

Keep one working copy per machine, in `models/`, and no copies elsewhere: once an
asset is in `models/` and in the store, the download and its unpacked folder can
go.

## Scenes

`Scenes/` has the same layout as `scenes/` here:

| In `Scenes/` | What | Master copy |
|---|---|---|
| `FeatureBased/Geometry/` | the four `sponza_new*.RISEscene` files | this repository; after changing one here, copy it there again |
| `Internal/` | the gitignored `scenes/Internal/` (20 scenes), which uses `risemesh/internal/` | the store, since 2026-12-22, because the repository does not track them; after changing one, copy it there again |

A scene that needs a stored model must name it by its `models/...` path, never by
an absolute path.

The `Internal/` scenes were brought up to the current scene format when they were
stored, and 18 of the 20 load cleanly. Three textures they use are lost: `pool` needs
`textures/greenmarble.png` and `textures/stonetile.png`, and `scout` needs
`textures/scout_tex.png`. Those two scenes load only in part until the textures
are found and stored.

## Archives

`Archives/` keeps large downloads as the original zips until a scene needs them.
`Archives/SHA256SUMS` has their checksums. There is nothing to copy for any
current scene.

| In `Archives/` | What | Main formats |
|---|---|---|
| `JungleRuins_1_0_1b.zip` (4.3 GB) | Jungle Ruins | USD, Blender |
| `NewSponza/pkg_c_trees.zip` (1.0 GB) | New Sponza cypress trees | glTF, USD, FBX |
| `NewSponza/pkg_e_knight_anim.zip` (1.2 GB) | New Sponza animated knight | USD, Alembic, FBX |
| `NewSponza/pkg_f_flood1.zip` (2.9 GB) | New Sponza flood | Alembic, Blender |
| `NewSponza/PKG_G_Explosion.zip` (9.8 GB) | New Sponza explosion | OpenVDB, Houdini, Blender |

When a scene starts using one, unpack the files it needs into `Models/` as
described below.

## Adding an asset

1. Put it in `Models/` at the path it should have under `models/`. For New Sponza,
   put each package's `.gltf`, `.bin` and `textures/` directly in its package
   folder, without the second nested folder Intel's archives unpack to.
2. Add its checksums from inside `Models/`, for example
   `find gltf/NewSponza/main_sponza -type f ! -name .DS_Store -exec shasum -a 256 {} + >> SHA256SUMS`.
3. Copy the scenes that use it into `Scenes/`, at their path under `scenes/`.
4. Update the tables here and in `Models/README.md`, and check that the path is
   gitignored in this repository.
5. Wait for Drive to finish uploading before deleting any other copy.

On Windows a file that is still uploading has a Drive ID starting with `local-`.
This lists them, so no output means the upload is done:

```powershell
Get-ChildItem "G:\My Drive\08 Tech & Renders\Development\RISE" -Recurse -File | Where-Object { (Get-Content -LiteralPath $_.FullName -Stream user.drive.id) -like 'local-*' }
```
