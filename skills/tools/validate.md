# validate
> hook: Validate a scene with NO side effects, returning structured diagnostics {severity,code,message,offset,length}.

Full reference for the `validate` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Validate a scene with NO side effects, returning structured diagnostics {severity,code,message,offset,length}. Call it with NO ARGUMENTS to check the CURRENT scene -- that is the normal way to verify your own edit, and it also returns the headVersion it validated. Do NOT re-send the document you just edited: the engine already has it, and echoing a whole scene back costs thousands of output tokens for nothing. Pass 'text' only to check a CANDIDATE document you have not applied (e.g. a from-scratch scene you are composing); that form is STATELESS and works with no scene loaded, while the no-argument form needs a loaded scene. An empty diagnostics array means no SEMANTIC errors were found -- it does not check for the 'RISE ASCII SCENE 7' header a candidate still needs in order to load. The result's 'validated' field ('head' or 'text') says which document was actually checked. NOTE under a propose-only posture: an edit that came back status='staged' is NOT in the head yet, so the no-argument form will not see it.

## Parameters

- `text` (string): OPTIONAL candidate scene text (a full .RISEscene document) to validate INSTEAD of the current scene. Omit it to validate the current scene -- do NOT re-send the document you just edited.
