#!/usr/bin/env python3
"""Sync sokol-tools build files to tint-extract's cc_sources.txt.

The extract (ext/tint-extract/release.sh) decides which .cc files exist and
writes cc_sources.txt. This script copies that list into fibs.ts and build.zig
so the compile set cannot drift from the extract.

Run from anywhere, after updating ext/tint-extract:

    python3 scripts/sync-tint-sources.py

To only check that the build files are in sync (no writes, fails if not):

    python3 scripts/sync-tint-sources.py --check

Reads:
    ext/tint-extract/cc_sources.txt

Writes (between markers, only if out of sync):
    fibs.ts
    build.zig

Markers (must exist in the build files):

    // sync-tint-sources:begin
    // sync-tint-sources:end

Fails if the list is missing, a listed file is absent, or src/tint has an
extra .cc that is not in the list.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

BEGIN = "// sync-tint-sources:begin"
END = "// sync-tint-sources:end"

def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent

def read_list(path: Path) -> list[str]:
    if not path.is_file():
        sys.exit(f"error: missing {path} (update ext/tint-extract first)")
    files: list[str] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        files.append(line)
    if not files:
        sys.exit(f"error: no source entries in {path}")
    return files

def disk_cc(tint_src: Path) -> set[str]:
    if not tint_src.is_dir():
        sys.exit(f"error: Tint extract missing: {tint_src}")
    return {
        p.relative_to(tint_src).as_posix()
        for p in tint_src.rglob("*.cc")
        if p.is_file()
    }

def check_list(extract: Path, listed: list[str]) -> None:
    tint_src = extract / "src" / "tint"
    on_disk = disk_cc(tint_src)
    listed_set = set(listed)
    missing = sorted(listed_set - on_disk)
    extra = sorted(on_disk - listed_set)
    if missing or extra:
        for name in missing:
            print(f"error: listed but missing: {name}", file=sys.stderr)
        for name in extra:
            print(f"error: on disk but not listed: {name}", file=sys.stderr)
        sys.exit("error: cc_sources.txt does not match src/tint (re-run release.sh)")

def synced_text(path: Path, lines: list[str]) -> tuple[str, str]:
    """Return the current text of a build file, and the text with `lines` between the markers."""
    text = path.read_text(encoding="utf-8")
    if BEGIN not in text or END not in text:
        sys.exit(f"error: missing {BEGIN!r} / {END!r} markers in {path}")
    before, rest = text.split(BEGIN, 1)
    _, after = rest.split(END, 1)
    begin_indent = before.rsplit("\n", 1)[-1]
    body = "".join(f"{begin_indent}{line}\n" for line in lines)
    return text, f"{before}{BEGIN}\n{body}{begin_indent}{END}{after}"

def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--extract",
        type=Path,
        default=None,
        help="path to tint-extract (default: <repo>/ext/tint-extract)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="only check that fibs.ts and build.zig are in sync, don't write them",
    )
    args = parser.parse_args()

    root = repo_root()
    extract = (args.extract or (root / "ext" / "tint-extract")).resolve()
    sources = extract / "cc_sources.txt"
    listed = read_list(sources)
    check_list(extract, listed)

    targets = [
        (root / "fibs.ts", [f"'{name}'," for name in listed]),
        (root / "build.zig", [f'"{name}",' for name in listed]),
    ]
    stale = []
    for path, lines in targets:
        current, synced = synced_text(path, lines)
        if current != synced:
            stale.append(path.name)
            if not args.check:
                # keep the file's line endings (write_text() would use the platform's)
                newline = "\r\n" if b"\r\n" in path.read_bytes() else "\n"
                path.write_bytes(synced.replace("\n", newline).encode("utf-8"))

    if args.check:
        if stale:
            for name in stale:
                print(f"error: {name} is out of sync with {sources}", file=sys.stderr)
            sys.exit("error: run scripts/sync-tint-sources.py to update it")
        print(f"fibs.ts and build.zig are in sync with {len(listed)} Tint sources in {sources}")
        return 0

    print(f"synced {len(listed)} Tint sources from {sources}")
    for path, _ in targets:
        print(f"  {path.name}: {'updated' if path.name in stale else 'unchanged'}")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
