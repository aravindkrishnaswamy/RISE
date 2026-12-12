# read_log
> hook: Read the RISE log drawer's lines (events, warnings, errors), and tail it with a cursor.

Full reference for the `read_log` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

The lines the window's log drawer shows: events, warnings, errors and fatal errors (not info), oldest first. Headless, the same lines from this process.

- Without `since`: the drawer's last `limit` lines (since the user last cleared it).
- With `since`: the lines after it, oldest first, at most `limit`. Pass the `next` of the previous answer to read only what is new. A `since` from before the user's last clear starts at the clear: you never see a line the drawer no longer shows.

Returns `{ok, lines:[{seq, level, text, timeMs}], next, more, missed?}`. `level` is `event`, `warning`, `error` or `fatal`. `more:true`: more lines wait after the last one returned; call again with `since:next`. `missed`: lines after your `since` (or the last clear) that are no longer held (the log keeps the last 2,000). A line longer than 1,000 bytes is cut; an answer holds at most about 24 KB of text.

Changes nothing.

## Parameters

- `since` (number): OPTIONAL. The `next` of an earlier read_log.
- `limit` (number): OPTIONAL lines, 1 to 200 (default 50); outside that range the call is refused (-32602).

## Example

`read_log{}` once, then `read_log{since:<next>}` after each step to see what it logged.
