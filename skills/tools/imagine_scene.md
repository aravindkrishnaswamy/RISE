# imagine_scene
> hook: Hold a picture you made of the finished scene as this session's target; later renders are shown beneath it.

Full reference for the `imagine_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Imagine the finished scene before you build it, then keep checking yourself against what you imagined.

In the RISE app's own chat, pass only `description`: your provider draws the picture, and the file steps and `imagePath` below do not apply to you. Over MCP from another harness, RISE does not generate images, so you bring the picture:

1. Write your own description of the finished scene: what is in it, how it is arranged, how it is lit, what it feels like.
2. Make ONE image of that description with your own image tool. Ask for a simple, flat-shaded 3D-render look: painterly concept art, haze and photographic blur are targets a renderer working from simple shapes cannot approach.
3. Save it as PNG or JPEG under the project root (the open scene's directory, or the server's `--root`).
4. Call `imagine_scene{description, imagePath}`.

Once a target exists, every full-frame production render (not draft, not a `mode:` render, not an isolate or zoom render) also carries a `sceneTarget` block: {imagined, targetWidth, targetHeight, composite, compositeWidth, compositeHeight}. Any such render you ask an image of shows the target ABOVE your render in one picture, separated by a grey rule. The render half is the size the frame alone would have been. There is no score and no similarity number, nothing is gated on the target, and no reproduction is expected: it is a reminder of what you set out to make. For a number, register the picture with `set_reference_image` and use `compare_to_reference`.

Called without `imagePath` it changes nothing and answers `ok:false, needsImage:true` with these steps. If you have no image tool, skip this verb: no call is blocked by the absence of a target.

The file rules are those of `set_reference_image`, except that the long edge may be up to (not including) 32 times the short one: PNG or JPEG by content, at most 16 MiB and 4096x4096 pixels' worth of image, under the project root, no `..`, no symbolic links, no extra hard links; an untitled scene must be saved first. RISE keeps its own copy with the long edge reduced to 512 pixels. Calling it again replaces the target. The target belongs to this session: closing the client, revoking access, a save-as of the window's scene and `new_scene` all drop it.

It changes nothing in the document: no chunk, no head version, no undo step. Returns {ok, imagined, replacedPreviousTarget, needsImage?, reason?, provider?, model?, width, height, png_base64, message}; the picture as kept also comes back as an image block. `ok:false` is a refusal that changed nothing, with a `reason` (`needs_image`, `bad_description`, or one of `set_reference_image`'s path and picture reasons).

## Parameters

- `description` (string): REQUIRED. Your own words for what the finished scene should look like, at most 8192 bytes.
- `imagePath` (string): MCP sessions only. The picture you made, PNG or JPEG, relative to the project root. Omit it to be told how to supply one.
