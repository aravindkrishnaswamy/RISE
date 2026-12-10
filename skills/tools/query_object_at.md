# query_object_at
> hook: Identify WHICH single object is at one pixel (x,y) -- the cheap, single-answer alternative to render mode:"obj

Full reference for the `query_object_at` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Identify WHICH single object is at one pixel (x,y) -- the cheap, single-answer alternative to render mode:"objectmap" when you just need to name or locate ONE object (e.g. before moving/editing it) rather than see the whole segmentation. Returns {hit,name,kind,pixelX,pixelY,width,height,message}: hit is false (a NORMAL result, not an error) when the pixel is empty background -- name is "" in that case. `width`/`height`/`camera` compose EXACTLY like render's own overrides (ephemeral, captured and restored, never touch the document) -- use `camera` to aim at an object, then query its known screen position. An out-of-range x/y for the EFFECTIVE dims is a clean error, not a silent hit:false. `name` is the SAME legend name a mode:"objectmap" render would report for that pixel (the same instance-array `grid[i,j]`-is-not-a-CST-chunk caveat applies -- target the GENERATOR chunk to edit it, not the instance name). Works even on a scene with no active production rasterizer (it runs its own cheap identity render internally, costing about one small render, NOT a full beauty render).

## Parameters

- `x` (number): REQUIRED integer pixel X coordinate, in the EFFECTIVE film dims (the width/height override below when both are given, else the scene's authored dims).
- `y` (number): REQUIRED integer pixel Y coordinate, same effective-dims rule as `x`.
- `width` (number): OPTIONAL transient film-width override in pixels, CLAMPED to [16,512]. Must be paired with `height`. Composes exactly like render's own width/height override -- NEVER mutates the scene document.
- `height` (number): OPTIONAL transient film-height override in pixels, CLAMPED to [16,512]. Must be paired with `width`.
- `camera` (object): OPTIONAL ephemeral override of the ACTIVE camera's pose for THIS render only. The camera's properties are captured before the override and restored after, so they are byte-for-byte identical before and after the call whether or not an override was requested. location/lookat must be supplied together; each vector field must parse as EXACTLY 3 finite numbers (wrong token count or non-numeric components are rejected, not silently ignored).
- `camera.location` (string): Camera position "x y z" -- EXACTLY 3 whitespace-separated finite numbers (e.g. "0 5 10"). Required together with lookat.
- `camera.lookat` (string): Look-at target "x y z" -- EXACTLY 3 whitespace-separated finite numbers. Required together with location.
- `camera.up` (string): OPTIONAL up vector "x y z" -- EXACTLY 3 whitespace-separated finite numbers.
- `camera.fov` (number): OPTIONAL field of view in DEGREES, strictly inside the open interval (0, 180).
