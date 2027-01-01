#!/usr/bin/env python3
"""Unzip an archive without overwriting existing files.

Each entry is extracted under the destination directory (preserving the
archive's internal paths). When the target path already exists, the new
file is renamed by inserting ``_<letters>`` before its extension --
``photo_a.jpg``, ``photo_b.jpg``, ..., ``photo_z.jpg``, ``photo_aa.jpg``,
``photo_ab.jpg``, ..., ``photo_zz.jpg``, ``photo_aaa.jpg``, ... --
using the first suffix that is free, so nothing is overwritten. The
letter sequence counts like spreadsheet columns (a..z, aa..az, ba..zz,
aaa..), so it never runs out: when every one- and two-letter suffix is
taken, three-letter suffixes follow, and so on.
Entries are also renamed this way when an archive contains the same
path more than once. Absolute or ``..`` entry paths are skipped.
"""

import argparse
import shutil
import stat
import sys
import zipfile
from pathlib import Path, PurePosixPath


def _suffix(index):
    """0->a, ..., 25->z, 26->aa, ..., 51->az, 52->ba, ..., 701->zz, 702->aaa, ..."""
    text = ""
    index += 1
    while index:
        index, rem = divmod(index - 1, 26)
        text = chr(ord("a") + rem) + text
    return text


def _unique(target):
    """First non-existing variant of target (target itself when free)."""
    if not target.exists() and not target.is_symlink():
        return target
    for index in range(10**9):
        candidate = target.with_name(f"{target.stem}_{_suffix(index)}{target.suffix}")
        if not candidate.exists() and not candidate.is_symlink():
            return candidate
    raise RuntimeError(f"no free rename for '{target}'")


def unzip_no_clobber(archive, dest):
    """Extract archive into dest without overwriting; return skipped count."""
    dest = Path(dest)
    archive = Path(archive)
    skipped = 0
    with zipfile.ZipFile(archive) as zf:
        dest.mkdir(parents=True, exist_ok=True)
        for info in zf.infolist():
            parts = PurePosixPath(info.filename).parts
            if info.filename.startswith("/") or ".." in parts:
                print(f"skipping unsafe entry: {info.filename}", file=sys.stderr)
                skipped += 1
                continue
            target = dest.joinpath(*parts)
            if info.is_dir():
                target.mkdir(parents=True, exist_ok=True)
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            final = _unique(target)
            with zf.open(info) as src, open(final, "wb") as dst:
                shutil.copyfileobj(src, dst, 1024 * 128)
            mode = stat.S_IMODE(info.external_attr >> 16)
            if mode:
                final.chmod(mode)
            if final != target:
                print(f"{target} exists -> {final}")
    return skipped


def main():
    parser = argparse.ArgumentParser(
        description="Unzip without overwriting: existing targets get a "
                    "_<letters> suffix (photo_a.jpg, photo_b.jpg, ...)")
    parser.add_argument("archive", help="ZIP archive to extract")
    parser.add_argument("dest", nargs="?", default=".",
                        help="Destination directory (default: current directory)")
    args = parser.parse_args()
    try:
        skipped = unzip_no_clobber(args.archive, args.dest)
    except (OSError, zipfile.BadZipFile) as exc:
        print(f"unzip_noclobber: {exc}", file=sys.stderr)
        return 1
    return 1 if skipped else 0


if __name__ == "__main__":
    sys.exit(main())
