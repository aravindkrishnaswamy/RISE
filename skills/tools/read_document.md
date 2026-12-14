# read_document
> hook: Read the current scene as canonical .RISEscene text plus headVersion {uuid,revision}.

Full reference for the `read_document` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Read the current scene head as canonical .RISEscene text, plus its optimistic-concurrency headVersion {uuid,revision}. Works with NO scene loaded (hasDocument:false, headVersion {0,0}) -- an agent starting from scratch calls this first. Pass the returned headVersion back as baseHeadVersion on any of the 6 mutating tools (propose_patch/propose_patches/insert_chunk/insert_chunks/remove_chunk/remove_chunks) to guard against editing a stale head. A large scene does not have to come back whole: the document is a list of pieces (a chunk plus the comments/blank lines before it; the header rides on the first). A piece's text INCLUDES that leading text: strip it before insert_chunk. 'outline' lists them as {index,keyword,name,bytes}; 'chunks' (names), 'kinds' (chunk keywords) and 'offset' return text, in pages that end with next:{offset,byteOffset,ifHeadVersion} until the whole document has been read (a piece bigger than a page comes in slices). Pass next back, ifHeadVersion included: if the document was edited meanwhile you get status:"conflict" instead of a page spliced from two versions. On external MCP sessions a bare read whose MCP response would exceed 36 KB returns outline page 1 with truncated:true.

## Parameters

- `outline` (boolean): OPTIONAL, default false: list the pieces as {index,keyword,name,bytes} instead of returning text. Takes kinds/chunks/offset/limit too.
- `chunks` (array of strings): OPTIONAL chunk NAMES (or "keyword/name"): return those chunks' text, each preceded by its leading comments/blank lines (strip before insert_chunk). Unmatched names come back in 'unmatched'.
- `kinds` (array of strings): OPTIONAL chunk keywords (e.g. "standard_object", "film"): every chunk of those kinds, with any leading comments. With 'chunks', only named ones of those kinds.
- `offset` (number): OPTIONAL position of the first piece to return WITHIN THE SELECTION (an outline entry's `index` is its position in the whole document); pass back next.offset.
- `ifHeadVersion` ({uuid,revision}): OPTIONAL, from next.ifHeadVersion: a continuation fails with status=conflict if the document was edited since page 1.
- `limit` (number): OPTIONAL maximum number of pieces in this page (default: as many as fit).
- `byteOffset` (number): OPTIONAL byte position inside the piece at `offset`, to continue a sliced piece; pass back next.byteOffset.

## Reading a large scene

1. A bare `read_document` whose result would exceed 36 KB answers `{document:"", truncated:true, totalBytes, pieceCount, kindSummary, outline:[...page 1...], next}`. The text is not included.
2. **The pieces partition the document.** A chunk piece is the chunk's bytes preceded by the non-chunk text before it (the `RISE ASCII SCENE` header rides on the first piece; comments and blank lines ride on the chunk that follows them). A final piece with an empty keyword holds any trailing text. Concatenating every piece's `text`, in order, is the document byte for byte.
3. **Read it all:** call `{offset:0}`, then pass back `next.offset` and `next.byteOffset` until `next` is absent. Add `kinds` and/or `chunks` to read only a selection (the offset then counts within the selection).
4. **List it:** `{outline:true,offset:N}` pages the outline the same way; `kindSummary` (first page) gives per-keyword counts and bytes.
5. **A piece bigger than a page** (a huge mesh chunk) arrives in slices: each has `partial:true` and a `byteOffset`; follow `next` as usual. Slices end at a line boundary where possible.
6. **Unnamed chunks** (film, camera, rasterizer ...) cannot be asked for by name: use `kinds:["film"]`. A `chunks` name that is really such a keyword is reported in `unmatched` with that hint.
7. **Version.** Every page carries `headVersion`, and every `next` carries `ifHeadVersion` (the version of the page it continues). Pass it back: if the document was edited (or reloaded) in between, the call answers `{status:"conflict", message:"document changed since page 1 (rev X -> Y); restart from offset 0", headVersion}` and no page, so two versions are never spliced. Without `ifHeadVersion` a continuation is unchecked and reads whatever the head is now.
8. **Index vs offset.** An outline entry's `index` is the piece's position in the whole document. `offset` counts within the current selection (`kinds`/`chunks`); with no selector the two coincide.
