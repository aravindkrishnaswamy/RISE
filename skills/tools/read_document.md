# read_document
> hook: Read the current scene head as canonical .RISEscene text, plus its optimistic-concurrency headVersion {uuid,re

Full reference for the `read_document` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Read the current scene head as canonical .RISEscene text, plus its optimistic-concurrency headVersion {uuid,revision}. Works with NO scene loaded (hasDocument:false, headVersion {0,0}) -- an agent starting from scratch calls this first. Pass the returned headVersion back as baseHeadVersion on any of the 6 mutating tools (propose_patch/propose_patches/insert_chunk/insert_chunks/remove_chunk/remove_chunks) to guard against editing a stale head.
