#!/usr/bin/env python3
"""Generate the source-state half of renderer_build_v1."""

from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import subprocess


def git(repo: pathlib.Path, *args: str) -> bytes:
    return subprocess.check_output(
        ["git", "-C", str(repo), *args], stderr=subprocess.DEVNULL
    )


def c_string(value: str) -> str:
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def kernel_source_hash(repo: pathlib.Path) -> str:
    """SHA-256 over all GPU kernel sources, as build/scripts/compile_metal.sh computes it.

    The script embeds the hash of what it compiled, so the two differ if a
    kernel file is missing from a build list.
    """
    core = repo / "src" / "Library" / "RenderCore"
    listing = hashlib.sha256()
    for pattern in ("kernel/*.h", "metal/*.metal"):
        for path in sorted(core.glob(pattern)):
            if path.name.startswith("."):  # an editor's lock file; the script's *.h does not match it
                continue
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            listing.update(f"{digest}  {path.relative_to(core).as_posix()}\n".encode("utf-8"))
    return listing.hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo-root", required=True, type=pathlib.Path)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument(
        "--fp-contraction",
        required=True,
        choices=("off", "on", "fast", "compiler_default"),
    )
    parser.add_argument(
        "--optimization-mode",
        required=True,
        choices=("disabled", "O1", "O2", "O3", "Os", "Oz", "compiler_default"),
    )
    parser.add_argument(
        "--lto-mode",
        required=True,
        choices=("off", "thin", "full", "compiler_default"),
    )
    args = parser.parse_args()
    repo = args.repo_root.resolve()
    revision = git(repo, "rev-parse", "HEAD").decode("ascii").strip()
    status = git(repo, "status", "--porcelain=v1", "-z", "--untracked-files=all")
    material = bytearray(b"RISE-renderer-dirty-state-v1\0")
    material.extend(status)
    material.extend(git(repo, "diff", "--binary", "HEAD", "--"))
    entries = status.split(b"\0")
    for entry in sorted(item for item in entries if item.startswith(b"?? ")):
        relative = entry[3:].decode("utf-8", "surrogateescape")
        path = repo / relative
        material.extend(relative.encode("utf-8", "surrogateescape"))
        material.extend(b"\0")
        if path.is_file():
            material.extend(path.read_bytes())
        material.extend(b"\0")
    dirty_hash = hashlib.sha256(material).hexdigest()
    content = (
        "#ifndef RISE_RENDERER_BUILD_IDENTITY_GENERATED_H\n"
        "#define RISE_RENDERER_BUILD_IDENTITY_GENERATED_H\n"
        f"#define RISE_BUILD_SOURCE_REVISION {c_string(revision)}\n"
        f"#define RISE_BUILD_DIRTY_STATE {c_string('dirty' if status else 'clean')}\n"
        f"#define RISE_BUILD_DIRTY_DIFF_SHA256 {c_string(dirty_hash)}\n"
        f"#define RISE_BUILD_FP_CONTRACTION_MODE {c_string(args.fp_contraction)}\n"
        f"#define RISE_BUILD_OPTIMIZATION_MODE {c_string(args.optimization_mode)}\n"
        f"#define RISE_BUILD_LTO_MODE {c_string(args.lto_mode)}\n"
        f"#define RISE_BUILD_KERNEL_SOURCE_SHA256 {c_string(kernel_source_hash(repo))}\n"
        "#endif\n"
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if not args.output.exists() or args.output.read_text(encoding="utf-8") != content:
        # Write a temporary file and rename it over the header, so a build
        # running beside this one never reads a half-written header.
        temporary = args.output.with_name(f"{args.output.name}.tmp.{os.getpid()}")
        try:
            temporary.write_text(content, encoding="utf-8")
            os.replace(temporary, args.output)
        finally:
            if temporary.exists():
                temporary.unlink()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
