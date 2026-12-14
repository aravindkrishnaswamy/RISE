# read_image
> hook: Read the last render as an MCP image plus metadata; render first.

Full reference for the `read_image` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Read the last successful render's image. Returns an MCP image content block (inline PNG, so an MCP vision-capable client sees the rendered frame directly) PLUS a text block with the metadata {png_base64,byteLength,width,height,representation} (the same fields the underlying RPC verb returns, for a client that wants the raw base64/dims rather than the image block). Call `render` at least once first -- before any render this returns an image for whatever is cached (empty/default if nothing has rendered yet). IF THE LAST RENDER WAS mode:"objectmap": read at NATIVE size -- OMIT maxEdge. Downscaling box-blends the flat identity colours, corrupting the exact-byte legend match (maxEdge is for beauty/draft only). For richer scene understanding after production beauty, use representation:"perception": the returned single image carries beauty, reflectance, orientation, and log-distance together. Omitting maxEdge keeps native beauty behavior but bounds this larger atlas to 1024.

## Parameters

- `maxEdge` (number): OPTIONAL long-edge bound in pixels, CLAMPED to [16,1024]. Downscales the cached image (box filter, aspect-preserving, NEVER upscales) before encoding -- no re-render. Omit for native beauty; an omitted perception atlas is safely bounded to 1024.
- `representation` (string): OPTIONAL, "beauty" (default) or "perception". perception returns a conventional 2x2 atlas ordered [beauty, albedo; world-space normal, log depth] from the SAME production beauty render, plus source dimensions, guidePrefilter (fast/accurate), depth range, valid-depth count, and managed auxiliary-memory accounting (exact persistent payload and a conservative session peak bound). It is unavailable after draft/objectmap/view renders, render{perception:false}, or in builds compiled without PNG support.
