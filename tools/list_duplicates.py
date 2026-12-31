#!/usr/bin/env python3
"""List duplicate groups from an LMDB catalog.

Exports the catalog with ``db_to_json`` and joins
``duplicate_groups.member_file_ids`` to file paths, writing one group
header plus its member paths per group:

    Group 1 (exact, sha256):
      KEEP (oldest): /path/to/one/copy
      rm -- /path/to/other/copy

Members are listed oldest first. Groups are listed smallest first
(by their largest member's file size, unknown sizes last), so the
smallest duplicates come first and ``--limit`` keeps the smallest
groups. The oldest member of each group is marked ``KEEP (oldest)`` and every newer member is
written as an ``rm -- <path>`` command: for identical files the newer
ones are usually just later copies of the original. Ages use the
filesystem birth time (``ctime_ns`` when ``has_birth_time`` is set),
falling back to ``mtime_ns``. This is only a guess to guide manual
review/deletion, as in the ``--zero-size`` mode below.

With ``--zero-size`` it instead writes ``zero_size.txt``: one absolute
path per line for every catalogued file whose size is zero, with no
headers or decoration, so the file can be fed straight to a deletion
command, e.g. ``xargs -d '\\n' -r -a zero_size.txt rm -i --``.

With no arguments it exports ``filededup.lmdb`` to ``file_catalog.json``
and writes ``duplicates.txt`` in the current directory. The catalog itself
is only ever opened read-only, by ``db_to_json``.
"""

import argparse
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DETECTION_TYPES = ["exact", "similar_image", "similar_video", "similar_audio"]
FILE_TYPES = ["audio", "photo", "video", "data"]

_CATEGORY_TO_FILE_TYPE = {
    "audio": "audio",
    "image": "photo",
    "video": "video",
    "document": "data",
    "other": "data",
}

# Fallback extension sets mirroring core/config.cpp::classify_extension()
# for interchange records that omit a recognized "category" field.
_PHOTO_EXTS = frozenset({
    ".jpg", ".jpeg", ".png", ".gif", ".bmp", ".tif", ".tiff", ".webp",
    ".heic", ".heif", ".raw", ".cr2", ".cr3", ".nef", ".arw", ".dng",
    ".orf", ".rw2", ".pgm", ".ppm",
})
_VIDEO_EXTS = frozenset({
    ".mp4", ".mov", ".mkv", ".avi", ".wmv", ".flv", ".webm", ".m4v",
    ".mpg", ".mpeg", ".3gp", ".mts", ".m2ts",
})
_AUDIO_EXTS = frozenset({
    ".mp3", ".flac", ".wav", ".aac", ".m4a", ".ogg", ".opus", ".wma",
    ".aiff", ".alac",
})


def find_db_to_json(explicit):
    """Resolve the db_to_json executable, or return None."""
    if explicit:
        candidate = Path(explicit).expanduser()
        if candidate.is_file():
            return candidate
        return None
    on_path = shutil.which("db_to_json")
    if on_path:
        return Path(on_path)
    script_dir = Path(__file__).resolve().parent
    for candidate in (script_dir.parent / "build" / "db_to_json",
                      Path.cwd() / "build" / "db_to_json"):
        if candidate.is_file():
            return candidate
    return None


def export_catalog(db_path, catalog_path, exporter):
    """Run db_to_json; return True on success (its stderr is forwarded)."""
    result = subprocess.run(
        [str(exporter), "--db", str(db_path), "--output", str(catalog_path)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        if result.stderr:
            print(result.stderr, file=sys.stderr, end="" if result.stderr.endswith("\n") else "\n")
        else:
            print(f"db_to_json failed with exit code {result.returncode}", file=sys.stderr)
        return False
    return True


def _is_zero_size(value):
    """True when an interchange ``size_bytes`` value is zero.

    Canonical exports carry ``size_bytes`` as a decimal string (``"0"``);
    accept a plain integer ``0`` as well. Anything unparseable is not
    treated as zero-size.
    """
    if isinstance(value, bool):
        return False
    try:
        return int(str(value)) == 0
    except (TypeError, ValueError):
        return False


def _int_or_none(value):
    """Parse an interchange integer field (decimal string or int); None if absent/invalid."""
    if isinstance(value, bool):
        return None
    try:
        return int(str(value))
    except (TypeError, ValueError):
        return None


def _age_ns(record):
    """Best age timestamp (ns) for a file record, or None when unknown.

    Prefer the filesystem birth time (``ctime_ns`` when ``has_birth_time``
    is set, mirroring duplicate_evaluator's oldest-birth preference);
    fall back to ``mtime_ns``, then an unflagged ``ctime_ns``. Zero is
    treated as missing (records may carry sentinel zeros).
    """
    if record.get("has_birth_time") is True:
        birth = _int_or_none(record.get("ctime_ns"))
        if birth:
            return birth
    mtime = _int_or_none(record.get("mtime_ns"))
    if mtime:
        return mtime
    ctime = _int_or_none(record.get("ctime_ns"))
    return ctime or None


def _group_max_size(group, sizes_by_id):
    """Largest known member size (bytes) of a group, or -1 when unknown."""
    if not isinstance(group, dict):
        return -1
    known = [sizes_by_id.get(str(mid)) for mid in (group.get("member_file_ids") or [])]
    known = [size for size in known if size is not None]
    return max(known) if known else -1


def sort_groups_by_size(groups, sizes_by_id):
    """Groups ascending by largest member file size (stable for ties; unknown last)."""

    def key(group):
        size = _group_max_size(group, sizes_by_id)
        return (size < 0, size)

    return sorted(groups, key=key)


def _absolutize(path):
    """Return the absolute form of a catalogued path (see load_records)."""
    path = str(path)
    if path and not os.path.isabs(path):
        path = os.path.normpath(os.path.join(os.getcwd(), path))
    return path


def _classify_file_type(record, path):
    """Map a catalog file record to one of FILE_TYPES (audio/photo/video/data)."""
    category = record.get("category")
    if isinstance(category, str):
        mapped = _CATEGORY_TO_FILE_TYPE.get(category.lower())
        if mapped is not None:
            return mapped
    ext = Path(path).suffix.lower()
    if ext in _AUDIO_EXTS:
        return "audio"
    if ext in _PHOTO_EXTS:
        return "photo"
    if ext in _VIDEO_EXTS:
        return "video"
    return "data"


def load_records(catalog_path):
    """Load the interchange document.

    Returns ``(files_by_id, file_types_by_id, groups, zero_size_entries,
    ages_by_id, sizes_by_id)`` where ``file_types_by_id`` maps each
    file_id string to its file type (``audio``, ``photo``, ``video``, or
    ``data``), ``zero_size_entries`` holds ``(absolutized_path, file_type)``
    tuples for every file record whose ``size_bytes`` is zero, in export
    order, and ``ages_by_id`` / ``sizes_by_id`` map each file_id string to
    an age timestamp in ns (see :func:`_age_ns`) / a size in bytes, or
    ``None`` when unknown.
    """
    with open(catalog_path, encoding="utf-8") as fh:
        document = json.load(fh)
    records = document.get("records") if isinstance(document, dict) else None
    if not isinstance(records, dict) or "files" not in records or "duplicate_groups" not in records:
        raise ValueError(
            f"'{catalog_path}' is not a catalog interchange document "
            "(missing records.files / records.duplicate_groups)"
        )
    files = records["files"]
    groups = records["duplicate_groups"]
    if not isinstance(files, list) or not isinstance(groups, list):
        raise ValueError(f"'{catalog_path}': records.files and records.duplicate_groups must be arrays")
    by_id = {}
    file_types_by_id = {}
    ages_by_id = {}
    sizes_by_id = {}
    zero_size_entries = []
    for record in files:
        if isinstance(record, dict) and "file_id" in record and isinstance(record.get("path"), str):
            # Display full paths: absolutize legacy relative paths (e.g.
            # "File_Review/...") stored by older organizer runs.
            path = _absolutize(record["path"])
            fid = str(record["file_id"])
            ftype = _classify_file_type(record, path)
            by_id[fid] = path
            file_types_by_id[fid] = ftype
            ages_by_id[fid] = _age_ns(record)
            sizes_by_id[fid] = _int_or_none(record.get("size_bytes"))
            if path and _is_zero_size(record.get("size_bytes")):
                zero_size_entries.append((path, ftype))
    return by_id, file_types_by_id, groups, zero_size_entries, ages_by_id, sizes_by_id


def write_listing(groups, by_id, out_path, ages_by_id=None):
    """Write the listing atomically; return (member_files, surplus, unresolved).

    Resolved members are listed oldest first: when at least two members
    have a known age, the oldest is marked ``KEEP (oldest)`` and each
    newer aged member is written as an ``rm -- <path>`` command (path
    shell-quoted). Members without a known age, and groups with fewer
    than two aged members, stay unmarked.
    """
    out_path = Path(out_path)
    parent = out_path.parent if str(out_path.parent) else Path(".")
    member_files = 0
    surplus = 0
    unresolved = 0
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", newline="\n", dir=parent, prefix=out_path.name + ".",
            suffix=".tmp", delete=False,
        ) as fh:
            tmp = Path(fh.name)
            for group in groups:
                if not isinstance(group, dict):
                    continue
                members = group.get("member_file_ids") or []
                fh.write(
                    f"Group {group.get('group_id', '?')} "
                    f"({group.get('detection_type', 'unknown')}, "
                    f"{group.get('matching_algorithm', 'unknown')}):\n"
                )
                if len(members) > 1:
                    surplus += len(members) - 1
                member_files += len(members)
                resolved = []
                missing = []
                for member_id in members:
                    path = by_id.get(str(member_id))
                    if path is None:
                        missing.append(member_id)
                    else:
                        age = ages_by_id.get(str(member_id)) if ages_by_id else None
                        resolved.append((member_id, path, age))
                # Oldest first; unknown ages last, paths break ties.
                resolved.sort(
                    key=lambda item: (
                        item[2] is None,
                        item[2] if item[2] is not None else 0,
                        item[1],
                    )
                )
                aged = [item for item in resolved if item[2] is not None]
                keep_id = aged[0][0] if len(aged) > 1 else None
                for member_id, path, age in resolved:
                    if keep_id is not None and member_id == keep_id:
                        fh.write(f"  KEEP (oldest): {path}\n")
                    elif keep_id is not None and age is not None:
                        fh.write(f"  rm -- {shlex.quote(path)}\n")
                    else:
                        fh.write(f"  {path}\n")
                for member_id in missing:
                    unresolved += 1
                    fh.write(f"  <missing file_id {member_id}>\n")
        tmp.replace(out_path)
    except OSError as exc:
        if tmp is not None:
            tmp.unlink(missing_ok=True)
        raise OSError(f"cannot write '{out_path}': {exc}") from exc
    return member_files, surplus, unresolved


def write_zero_size_listing(paths, out_path):
    """Write zero-size paths atomically, one absolute path per line.

    The format is deliberately bare — no headers, indentation, or comments —
    so the file can be fed directly to ``rm`` via xargs. Paths containing
    a newline (LF) cannot be represented in this format and are omitted;
    a carriage return is just path data for ``xargs -d '\\n'`` and is
    preserved. Returns ``(written, skipped)``.
    """
    out_path = Path(out_path)
    parent = out_path.parent if str(out_path.parent) else Path(".")
    written = 0
    skipped = 0
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", newline="\n", dir=parent, prefix=out_path.name + ".",
            suffix=".tmp", delete=False,
        ) as fh:
            tmp = Path(fh.name)
            for path in paths:
                if "\n" in path:
                    skipped += 1
                    continue
                fh.write(f"{path}\n")
                written += 1
        tmp.replace(out_path)
    except OSError as exc:
        if tmp is not None:
            tmp.unlink(missing_ok=True)
        raise OSError(f"cannot write '{out_path}': {exc}") from exc
    return written, skipped


def main():
    ap = argparse.ArgumentParser(
        description="Export an LMDB catalog and list its duplicate groups or zero-size files"
    )
    ap.add_argument("--db", default="filededup.lmdb",
                    help="Existing LMDB catalog directory (default: filededup.lmdb)")
    ap.add_argument("--catalog", default="file_catalog.json",
                    help="Interchange JSON to write via db_to_json (default: file_catalog.json)")
    ap.add_argument("--output", "--out", dest="output", default=None,
                    help="Text listing to write (default: duplicates.txt, or "
                         "zero_size.txt with --zero-size)")
    ap.add_argument("--db-to-json", default=None,
                    help="Path to db_to_json (default: search PATH, then build/db_to_json)")
    ap.add_argument("--type", dest="types", action="append", choices=DETECTION_TYPES,
                    help="Only list groups of this detection type (repeatable; default: all)")
    ap.add_argument("--file-type", dest="file_types", action="append", choices=FILE_TYPES,
                    help="Only include files/groups of this file type: audio, photo, "
                         "video, or data (documents/other). Repeatable; works in both "
                         "duplicate-group and --zero-size modes (default: all)")
    ap.add_argument("--limit", type=int, default=None,
                    help="Stop after N groups (default: no limit)")
    ap.add_argument("--zero-size", action="store_true",
                    help="List zero-size files instead of duplicate groups: one "
                         "absolute path per line, suitable as input to rm via xargs")
    ap.add_argument("--quiet", action="store_true",
                    help="Suppress the stdout summary")
    args = ap.parse_args()

    if args.limit is not None and args.limit <= 0:
        print("--limit must be a positive integer", file=sys.stderr)
        return 2

    if args.zero_size and (args.types or args.limit is not None):
        print("--zero-size cannot be combined with --type or --limit", file=sys.stderr)
        return 2

    if args.output is not None and not args.output:
        print("--output must not be empty", file=sys.stderr)
        return 2

    output = args.output if args.output is not None else (
        "zero_size.txt" if args.zero_size else "duplicates.txt"
    )

    if not Path(args.db).exists():
        print(
            f"catalog '{args.db}' not found; create it with "
            "'filededup catalog init' and scan first",
            file=sys.stderr,
        )
        return 1

    exporter = find_db_to_json(args.db_to_json)
    if exporter is None:
        if args.db_to_json:
            print(f"db_to_json executable not found: '{args.db_to_json}'", file=sys.stderr)
        else:
            print(
                "db_to_json not found on PATH or in build/db_to_json; build it "
                "with 'cmake --build build', install the tools, or pass --db-to-json",
                file=sys.stderr,
            )
        return 1

    if not export_catalog(args.db, args.catalog, exporter):
        return 1

    try:
        by_id, file_types_by_id, groups, zero_size_entries, ages_by_id, sizes_by_id = load_records(
            args.catalog
        )
    except (OSError, ValueError) as exc:
        print(str(exc), file=sys.stderr)
        return 1

    wanted_file_types = set(args.file_types) if args.file_types else None

    if args.zero_size:
        zero_size_paths = [
            path for path, ftype in zero_size_entries
            if wanted_file_types is None or ftype in wanted_file_types
        ]
        try:
            written, skipped = write_zero_size_listing(zero_size_paths, output)
        except OSError as exc:
            print(str(exc), file=sys.stderr)
            return 1
        if not args.quiet:
            print(f"Wrote {written} zero-size file path(s) to {output}")
        if skipped:
            print(f"Warning: {skipped} zero-size path(s) contained a newline "
                  "and were omitted", file=sys.stderr)
        return 0

    if args.types:
        wanted = set(args.types)
        groups = [g for g in groups if isinstance(g, dict) and g.get("detection_type") in wanted]
    if wanted_file_types is not None:
        groups = [
            g for g in groups
            if isinstance(g, dict) and any(
                file_types_by_id.get(str(mid)) in wanted_file_types
                for mid in (g.get("member_file_ids") or [])
            )
        ]
    # Smallest groups first, so --limit keeps the smallest ones.
    groups = sort_groups_by_size(groups, sizes_by_id)
    if args.limit is not None:
        groups = groups[: args.limit]

    try:
        member_files, surplus, unresolved = write_listing(groups, by_id, output, ages_by_id)
    except OSError as exc:
        print(str(exc), file=sys.stderr)
        return 1

    if not args.quiet:
        print(f"Wrote {len(groups)} duplicate group(s) "
              f"({member_files} member file(s), {surplus} surplus cop"
              f"{'y' if surplus == 1 else 'ies'}) to {output}")
    if unresolved:
        print(f"Warning: {unresolved} member file_id(s) had no file record", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
