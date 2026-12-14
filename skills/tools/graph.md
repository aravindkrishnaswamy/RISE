# graph
> hook: Rewire, duplicate or delete a Material / Object Graph node with the canvas's own legality, cycle and ownership checks.

Full reference for the `graph` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

The node-graph canvas (the Material Graph and the Object Graph) checks every wire the user drags: the slot must accept that kind of node, the wire must not make a cycle, and a node several graphs use is not rewritten under the others. Editing the scene text skips all of that. `graph` runs the same checks and makes the same single undo step, so a refusal here says what the canvas would say. GUI Full control only.

Nodes are named as `app_state` and the canvas name them. `category` and `sourceCategory` (`painter`, `function`, `material`, `geometry`, `modifier`, `object`, `medium`, `light`) are only needed when a name is declared as more than one kind; the answer says `ambiguous` and names the kinds.

- `check{target, slot, source}`: would `target.slot = source` be accepted? Changes nothing, not even history. It runs every gate `connect` runs (legality, cycle, repeat-slot rules, ownership), so `ok:true` means the canvas's gates accept it. `check` is advisory, not a promise: `connect` can still be refused by an open edit (`busy`), a stale `baseHeadVersion` (`conflict`), a render, or the derive below. One thing it cannot see: the scene must still derive, and a source declared AFTER its target in the document does not (`connect` is then `refused`, "would not derive"; move the source above the target with `propose_patch`/`insert_chunk` first).
- `connect{target, slot, source}`: make it so. One undo step, labelled `<client>: graph connect target.slot`, and a row in Harness activity. A slot repeated on the node (a repeatable parameter) takes `occurrence` (0 is the first line). It rewires; it does not unbind (a slot can be set to `none` with `propose_patch`, which has no canvas check). `nowUnreferenced` names nodes the rewire left unused: it deletes none of them.
- `duplicate{target}`: fork a painter, function or material as the canvas's Duplicate does: a copy right after the original, named from it, keeping its links to the nodes downstream. The answer's `newName` is the copy.
- `delete{target, cascade?}`: remove a node nothing references. `cascade:true` also removes the nodes only it uses, in one undo step; a node another graph uses is never swept. `insert_chunk` and `remove_chunk` do not do this: `remove_chunk` removes one chunk and says what still names it; it has no cascade.

Returns `{ok, action, headVersion, undo:{available,label}}` plus `category` / `sourceCategory` as resolved, `removed`, `newName` or `nowUnreferenced` where they apply.

`ok:false` changes nothing (`reason`, `retriable`, `message` as the canvas words it):
- `illegal`: the slot does not take that kind of node (the parser's own diagnostic). `canInsertScalarAdapter:true` means a colour painter into a scalar slot: insert a `scalar_painter` over it, then connect that.
- `cycle`: the source already depends on the target.
- `shared`: the target is used by several graphs (`shared` names it, `owners` and `referrers` the users), so the edit would change them too. Fork it: `duplicate` the shared node, `connect` the other user's slot to the copy (`newName`), then repeat the edit.
- `still_referenced` (delete): `referrers` names `chunk.param` that still use it; rewire those first. `cascade_shared`: the cascade would reach a node another graph uses.
- `unresolved`, `ambiguous`, `expression_driven`: no such node, two nodes by that name, or a node written as an expression (edit it in the document).
- `conflict` (`baseHeadVersion` is stale: read again), `busy` (an edit is open; retriable), `render_owns_scene` (retriable), `output_path`, `revoked`, `scene_closing`, `refused`.

## Parameters

- `action` (string): `check`, `connect`, `duplicate` or `delete`.
- `target` (string): the node.
- `slot` (string, check/connect): the target's parameter.
- `source` (string, check/connect): the node to point it at.
- `category`, `sourceCategory` (string, optional): see above.
- `occurrence` (number, check/connect, optional).
- `cascade` (boolean, delete, optional).
- `baseHeadVersion` ({uuid,revision}, connect/duplicate/delete, optional).

A parameter an action does not take is refused (-32602), naming the ones it does.

## Example

`graph{action:"check", target:"mat_wood", slot:"reflectance", source:"tex_grain"}`, then `graph{action:"connect", ...}`; a `shared` refusal on `blend_a`: `graph{action:"duplicate", target:"blend_a"}`, `graph{action:"connect", target:"mat_two", slot:"reflectance", source:<newName>}`, then the first edit again.
