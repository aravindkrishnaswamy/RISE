"""Write a staged file that a native build on another thread may be reading.

The add-on stages files (unpacked images, `.hair` grooms) at fixed paths that
several exports share: the interactive viewport's worker may be decoding one
while a final render or material preview exports the same scene.  Rewriting
the file in place would hand that reader a truncated half, so:

* identical content is not rewritten at all (the common case: an edit that
  did not touch this file);
* changed content goes to a temporary file beside the target and is renamed
  over it (``os.replace``, an atomic rename on POSIX), so a reader sees the
  old file or the new one, never a mix.  If the rename is refused
  (PermissionError -- Windows refuses to replace a file another handle has
  open), the write falls back to the in-place rewrite every version before
  this one did.
"""

from __future__ import annotations

import os
import threading


def write_staged_file(path: str, data: bytes) -> None:
    data = bytes(data)
    try:
        with open(path, "rb") as existing:
            if existing.read(len(data) + 1) == data:
                return
    except OSError:
        pass
    directory = os.path.dirname(os.path.abspath(path))
    temp_path = os.path.join(directory, ".%s.%d.%d.tmp" % (os.path.basename(path), os.getpid(), threading.get_ident()))
    try:
        with open(temp_path, "wb") as handle:
            handle.write(data)
        try:
            os.replace(temp_path, path)
        except PermissionError:
            try:
                os.remove(temp_path)
            except OSError:
                pass
            with open(path, "wb") as handle:
                handle.write(data)
    except BaseException:
        try:
            os.remove(temp_path)
        except OSError:
            pass
        raise
