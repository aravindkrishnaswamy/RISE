# read_skill
> hook: List or fetch scene-authoring skills (markdown).

Full reference for the `read_skill` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Progressive-disclosure scene-authoring skills. STATELESS, like read_schema -- works with no scene loaded. Omit 'name' to list the index; pass a listed name to fetch its markdown. An unrecognized or unsafe (path-traversal) name is rejected. (The listing form is genuinely useful HERE: an external MCP client has no RISE system prompt and so has no index until it asks. The in-app chat transport is the opposite case -- it injects the index into its prompt, and its own tool description says to skip the listing call.)

## Parameters

- `name` (string): OPTIONAL bare skill name (no '/', '\\', or ".."). Omit for the INDEX of all available skills ({name,title,hook} each); a name fetches that skill's full markdown.
