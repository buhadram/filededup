#!/usr/bin/env python3

import shutil
import stat
import sys
import zipfile
from pathlib import Path, PurePosixPath

'''
Usage:
python3 unzip_no_clobber.py archive.zip /target/dir
# /target/dir/photo.jpg exists -> /target/dir/photo_a.jpg
'''

def suffix(i):  # 0->a, 1->b, ..., 25->z, 26->aa, ...
    s = ""
    i += 1
    while i:
        i, r = divmod(i - 1, 26)
        s = chr(ord("a") + r) + s
    return s

def unique(target):
    if not target.exists() and not target.is_symlink():
        return target
    for i in range(10**9):
        candidate = target.with_name(f"{target.stem}_{suffix(i)}{target.suffix}")
        if not candidate.exists() and not candidate.is_symlink():
            return candidate

archive, dest = Path(sys.argv[1]), Path(sys.argv[2] if len(sys.argv) > 2 else ".")
with zipfile.ZipFile(archive) as z:
    for info in z.infolist():
        if info.is_dir():
            continue
        parts = PurePosixPath(info.filename).parts
        if info.filename.startswith("/") or ".." in parts:  # zip-slip guard
            print(f"skipping unsafe entry: {info.filename}", file=sys.stderr)
            continue
        target = dest.joinpath(*parts)
        target.parent.mkdir(parents=True, exist_ok=True)
        final = unique(target)
        with z.open(info) as src, open(final, "wb") as dst:
            shutil.copyfileobj(src, dst, 1024 * 128)
        mode = stat.S_IMODE(info.external_attr >> 16)
        if mode:
            final.chmod(mode)
        if final != target:
            print(f"{target} exists -> {final}")

