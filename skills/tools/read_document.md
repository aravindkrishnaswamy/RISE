# read_document
> hook: Read the current scene as canonical .RISEscene text plus headVersion {uuid,revision}.

Full reference for the `read_document` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Read the current scene head as canonical .RISEscene text, plus its optimistic-concurrency headVersion {uuid,revision}. Works with NO scene loaded (hasDocument:false, headVersion {0,0}) -- an agent starting from scratch calls this first. Pass the returned headVersion back as baseHeadVersion on any of the 6 mutating tools (propose_patch/propose_patches/insert_chunk/insert_chunks/remove_chunk/remove_chunks) to guard against editing a stale head. A large scene does not have to come back whole: 'outline' lists every chunk as {keyword,name,bytes}; 'chunks' (names) and 'kinds' (chunk keywords) return only those chunks' text. On external MCP sessions a bare read of a document over 48 KB returns the outline with truncated:true.

## Parameters

- `outline` (boolean): OPTIONAL, default false: return the chunk outline {keyword,name,bytes} per chunk instead of the text. Combine with 'kinds' to list a subset; not with 'chunks'.
- `chunks` (array of strings): OPTIONAL chunk NAMES (or "keyword/name"): return only those chunks' verbatim text, each with its keyword, name and bytes. Names that match nothing come back in 'unmatched'.
- `kinds` (array of strings): OPTIONAL chunk keywords (e.g. "standard_object"): return every chunk of those kinds. Combined with 'chunks' it selects named chunks of those kinds only.

## Paging a large scene

1. A bare `read_document` over 48 KB answers `{document:"", truncated:true, totalBytes, chunkCount, outline:[{keyword,name,bytes}...]}`. The text is not included.
2. A scene with thousands of chunks answers `outlineSummarized:true` and `kindSummary:[{keyword,count,bytes}]` instead of the per-chunk list; narrow with `kinds`, e.g. `{outline:true, kinds:["standard_object"]}`.
3. Fetch text with `{chunks:["name",...]}` and/or `{kinds:["keyword",...]}`. A selection over the limit leaves out whole chunks and names them in `omitted` (with `omittedCount`); ask for them in smaller calls.
4. `nonChunkBytes` is the part of the document that belongs to no chunk (the header, comments, blank lines). Chunk bytes plus `nonChunkBytes` equal `totalBytes`.
5. `headVersion` is always present and describes the same snapshot the outline or chunks came from.
