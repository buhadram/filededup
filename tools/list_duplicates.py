#!/usr/bin/env python3
"""List duplicate groups from an LMDB catalog.

Exports the catalog with ``db_to_json`` and joins
``duplicate_groups.member_file_ids`` to file paths, writing one group
header plus its member paths per group:

    Group 1 (exact, sha256):
      /path/to/one/copy
      /path/to/other/copy

With no arguments it exports ``filededup.lmdb`` to ``file_catalog.json``
and writes ``duplicates.txt`` in the current directory. The catalog itself
is only ever opened read-only, by ``db_to_json``.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DETECTION_TYPES = ["exact", "similar_image", "similar_video", "similar_audio"]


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


def load_records(catalog_path):
    """Load the interchange document and return (files_by_id, groups)."""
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
    for record in files:
        if isinstance(record, dict) and "file_id" in record and "path" in record:
            path = str(record["path"])
            # Display full paths: absolutize legacy relative paths (e.g.
            # "File_Review/...") stored by older organizer runs.
            if path and not os.path.isabs(path):
                path = os.path.normpath(os.path.join(os.getcwd(), path))
            by_id[str(record["file_id"])] = path
    return by_id, groups


def write_listing(groups, by_id, out_path):
    """Write the listing atomically; return (member_files, surplus, unresolved)."""
    out_path = Path(out_path)
    parent = out_path.parent if str(out_path.parent) else Path(".")
    member_files = 0
    surplus = 0
    unresolved = 0
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=parent, prefix=out_path.name + ".",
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
                for member_id in members:
                    member_files += 1
                    path = by_id.get(str(member_id))
                    if path is None:
                        unresolved += 1
                        fh.write(f"  <missing file_id {member_id}>\n")
                    else:
                        fh.write(f"  {path}\n")
        tmp.replace(out_path)
    except OSError as exc:
        if tmp is not None:
            tmp.unlink(missing_ok=True)
        raise OSError(f"cannot write '{out_path}': {exc}") from exc
    return member_files, surplus, unresolved


def main():
    ap = argparse.ArgumentParser(
        description="Export an LMDB catalog and list its duplicate groups with member paths"
    )
    ap.add_argument("--db", default="filededup.lmdb",
                    help="Existing LMDB catalog directory (default: filededup.lmdb)")
    ap.add_argument("--catalog", default="file_catalog.json",
                    help="Interchange JSON to write via db_to_json (default: file_catalog.json)")
    ap.add_argument("--output", "--out", dest="output", default="duplicates.txt",
                    help="Text listing to write (default: duplicates.txt)")
    ap.add_argument("--db-to-json", default=None,
                    help="Path to db_to_json (default: search PATH, then build/db_to_json)")
    ap.add_argument("--type", dest="types", action="append", choices=DETECTION_TYPES,
                    help="Only list groups of this detection type (repeatable; default: all)")
    ap.add_argument("--limit", type=int, default=None,
                    help="Stop after N groups (default: no limit)")
    ap.add_argument("--quiet", action="store_true",
                    help="Suppress the stdout summary")
    args = ap.parse_args()

    if args.limit is not None and args.limit <= 0:
        print("--limit must be a positive integer", file=sys.stderr)
        return 2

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
        by_id, groups = load_records(args.catalog)
    except (OSError, ValueError) as exc:
        print(str(exc), file=sys.stderr)
        return 1

    if args.types:
        wanted = set(args.types)
        groups = [g for g in groups if isinstance(g, dict) and g.get("detection_type") in wanted]
    if args.limit is not None:
        groups = groups[: args.limit]

    try:
        member_files, surplus, unresolved = write_listing(groups, by_id, args.output)
    except OSError as exc:
        print(str(exc), file=sys.stderr)
        return 1

    if not args.quiet:
        print(f"Wrote {len(groups)} duplicate group(s) "
              f"({member_files} member file(s), {surplus} surplus cop"
              f"{'y' if surplus == 1 else 'ies'}) to {args.output}")
        if unresolved:
            print(f"Warning: {unresolved} member file_id(s) had no file record", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
