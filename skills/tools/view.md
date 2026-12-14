# view
> hook: Set what the RISE window's viewport shows (a pane's camera, named views, home, axis views, render mode, x-ray), as the user's own view controls do.

Full reference for the `view` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Changes the user's VIEW, not the scene: the same controls the user has (the pane's vantage menu, free-fly, the navigation ball's axis nubs, Home, the Named Views panel, the render-mode menu and X-ray). GUI Full control only; headless has no viewport (`render{camera}` is how a headless session looks from elsewhere).

**The view is the user's, lent.** Before your first change RISE keeps the user's view: each pane's camera and mode, x-ray, the home view and the active camera. When your session ends (or the user revokes access) the window puts it back part by part, panes the layout hides included; a part the user changed since your last change is theirs and stays. Each change is a row in the window's Harness activity list; a run of view calls is one row.

Every accepted call returns `{ok:true, changed, pane, viewportCamera, viewport}`: `viewportCamera` is the pane's camera as `read_viewport` reports it (`source`, `name`, the pose and `cameraArgument`), `viewport` is `app_state`'s viewport block. So `read_viewport{}` straight after shows the new view.

Each action takes only the arguments listed for it (any other is `-32602`). `pane` defaults to the primary pane (`app_state` `viewport.primaryPane`; `viewport.panes` lists the visible ones).

| action | arguments | what it does |
|---|---|---|
| `free_fly` | `pane`, `camera` | Free-fly. Without `camera`: from what the pane shows now. With `camera` (`{location, lookat, up, fov}`, render{camera}'s form): at that pose; parts left out keep the pane's current view. A `viewportCamera.cameraArgument` from `render` or `read_viewport` fits as is. `fov` (degrees) is for a pinhole camera only. |
| `scene_camera` | `pane`, `name` | Back to the scene camera. `name` binds a pane other than 0 to that scene camera (pane 0 always shows the active one: `select{category:"camera"}` changes it). |
| `named_restore` | `pane`, `name` (required) | Show a named view. On pane 0 this is the Named Views panel's restore (free-fly at its pose); another pane follows the view. The same names `render{view}` takes. |
| `home` / `set_home` | `pane` | Go to the home view / make the pane's view the home view. |
| `axis` | `pane`, `axis` (required: `+x`, `-x`, `+y`, `-y`, `+z`, `-z`) | Look down a world axis at the same distance, as the navigation ball's nubs. |
| `mode` | `pane`, `mode`, `xray` | Render mode (`preview`, `normals`, `depth`, `facets`, `wireframe`) of the pane, and x-ray (every pane). |
| `named_capture` | `pane` (default 0), `name` (required) | Save the pane's current view as a named view, as the panel's capture. A name already taken is refused. `app_state` `viewport.namedViewsMine` lists the ones your session captured. |
| `named_update` / `named_delete` | `name` (required); `named_update` also `pane` (default 0) | Re-capture (from the pane) / remove a named view YOUR session captured. The user's own views, and one the user updated since, are refused (`user_view`): they are not saved anywhere and have no undo. Another session's capture is `not_yours`. |
| `named_promote` | `name` (required), `cameraName` | Make a named view a scene camera (the active one). A DOCUMENT edit: one undo step labelled with your name, answering `camera` (its name, deduplicated) and `headVersion`. |

`ok:false` changes nothing, with `reason`, `message` and `retriable`:

- `user_gesture`: the user is dragging in the viewport (a gizmo too), scrubbing, or has an edit open (retriable).
- `render_owns_scene`: a production or agent render holds the scene (retriable).
- `transaction_open` (retriable).
- `window_busy`: the window did not take the request in time, or is switching scenes or access (retriable).
- `no_such_pane`, `not_found`, `ambiguous` (two named views share the name), `name_taken`, `user_view`, `not_yours`, `no_home`, `refused` (the window's own setter said no; the message says what) (not retriable).
- `unknown_outcome`: the window took the request and has not finished it; read `app_state`.
- `scene_closing`.

A view change restarts the viewport's progressive refinement, as the user's own orbit does.

## Parameters

- `action` (string, required).
- `pane` (integer 0-3).
- `camera` (object): `location`, `lookat`, `up` ("x y z" strings), `fov` (number).
- `name` (string).
- `axis` (string).
- `mode` (string), `xray` (boolean).
- `cameraName` (string).

## Example

`view{action:"free_fly", camera:{location:"4 2 6", lookat:"0 0.5 0"}}`, then `read_viewport{}`; later `view{action:"scene_camera"}`.
