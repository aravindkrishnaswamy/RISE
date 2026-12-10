# read_schema
> hook: Read the JSON Schema for scene-file chunks.

Full reference for the `read_schema` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Read the JSON Schema for scene-file chunks. Pass 'keywords' (an array) to fetch SEVERAL chunk schemas in one call -- the default way to prepare for authoring, instead of a round-trip per chunk kind; 'keyword' for exactly one; 'category' to cheaply discover which chunk kinds exist; all three omitted for the WHOLE grammar (large). STATELESS -- works with no scene loaded. The descriptor registry IS the accepted-parameter set, so this schema can never drift from what the parser actually accepts.

## Parameters

- `keywords` (array): PREFERRED when you need more than one: an array of chunk keywords (at most 24, counting 'keyword' if you also send it) fetched in ONE call. 'schema' is then an ARRAY POSITIONALLY ALIGNED with this one -- schema[i] is keywords[i], never reordered, never collapsed -- and each entry also names its own 'keyword'. An unrecognized keyword occupies its own slot as {keyword, error}. Batch the chunk kinds you have DECIDED to use (typically 4-8); a full 24-entry batch runs roughly 30-45 KB depending on which kinds.
- `keyword` (string): OPTIONAL single chunk keyword (e.g. "sphere_geometry"). Use 'keywords' instead when you want two or more.
- `category` (string): OPTIONAL chunk category (e.g. "material", "geometry", "painter" -- the texture system -- "light", "rasterizer") to CHEAPLY list that category's keywords + one-line descriptions -- discovery only, no parameters. Follow it with ONE 'keywords' batch. Ignored when 'keyword' or 'keywords' is supplied.
