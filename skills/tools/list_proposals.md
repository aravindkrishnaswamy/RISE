# list_proposals
> hook: List every proposal staged on the live scene's queue, pending and resolved: {proposals:[{id,kind,target,param,value,status}]}.

Full reference for the `list_proposals` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

List every proposal staged on the live scene's proposal queue (pending AND resolved -- resolved entries stay for audit). Returns {proposals:[{id,kind,target,entityKind,param,value,chunkText,baseVersion,sessionLabel,status},...]}: `kind` is one of "param_edit"/"insert_chunk"/"remove_chunk"/"remove_chunks" (the batch remove stages as ONE entry); `status` is "pending"/"applied"/"rejected"/"conflict". READ-ONLY and available regardless of this session's autonomy posture -- listing the queue is not a mutation. Requires a scene to be loaded with a live controller attached (a headless CLI session with no in-app GUI owner returns an empty list, not an error -- there is no queue to list against).
