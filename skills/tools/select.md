# select
> hook: Select an entity in the RISE window, as an outliner pick: the inspector shows it, and a camera pick makes it the active camera.

Full reference for the `select` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Picks what the window's inspector shows, so "the selected object" means what you chose, exactly as the user's click in the outliner. GUI Full control only.

- `select{category, name}`: `category` is `camera`, `object`, `light`, `material`, `medium`, `painter`, `geometry` or `simulation`; `name` as `app_state` and the outliner name it. Picking an object also shows its material and medium, as the outliner does.
- A `camera` pick makes that camera the ACTIVE scene camera (the user's outliner does the same). It is not a document edit: it is part of the view the user lent you (see `view`), and the user's active camera comes back when your session ends unless they changed the view since. To keep a camera, edit the document.
- `select{}` clears the selection.

Rasterizers, film presets, animations and scene variants are not offered: picking one activates it in the scene, which is a scene change; edit the document instead.

Returns `{ok:true, selection:{category, name}}`; a camera pick also returns `viewportCamera` (the primary pane) and `viewport` (as `app_state`). Each call is a row in the window's Harness activity list (a run of them is one row). `app_state`'s `selection` shows it at once.

`ok:false` changes nothing: `not_found` (no such entity), `user_gesture`, `render_owns_scene`, `transaction_open`, `window_busy` (retriable), `refused`.

## Parameters

- `category` (string, with `name`).
- `name` (string, with `category`).

## Example

`select{category:"object", name:"obj_teapot"}`; `select{}` to clear.
