#!/usr/bin/env python3
"""Validate the filededup Unix manual pages under man/.

Checks, for every non-alias page:
  * required man(7) sections are present;
  * every long option of the corresponding tool (as printed by --help)
    is documented in the page (drift guard);
and, when the host provides them (groff / lexgrog / man from man-db):
  * `groff -man -ww` renders with exit 0 and no warnings;
  * `lexgrog` parses the NAME section (for mandb/whatis/apropos);
  * `man -M <repo>/man` resolves every tool name, the no-.py aliases,
    and the section 5/7 pages, and renders without warnings.

External-tool checks skip gracefully when the binary is unavailable.
Exit status: 0 = all executed checks passed, 1 = a check failed.
"""

import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
MAN_ROOT = REPO / "man"

# All installed Section 1 tools and their man pages.
SECTION1 = {
    "filededup": "filededup.1",
    "metadata_extractor": "metadata_extractor.1",
    "duplicate_detector": "duplicate_detector.1",
    "duplicate_evaluator": "duplicate_evaluator.1",
    "file_organizer": "file_organizer.1",
    "file_renamer": "file_renamer.1",
    "reporter": "reporter.1",
    "json_to_db": "json_to_db.1",
    "db_to_json": "db_to_json.1",
    "benchmark_catalog": "benchmark_catalog.1",
    "display_metadata.py": "display_metadata.py.1",
    "list_duplicates.py": "list_duplicates.py.1",
    "progress_server.py": "progress_server.py.1",
    "unzip_noclobber.py": "unzip_noclobber.py.1",
    "jsonlogfmt": "jsonlogfmt.1",
}
ALIASES = {  # .so stubs: name without .py -> target page file
    "display_metadata": "display_metadata.py.1",
    "list_duplicates": "list_duplicates.py.1",
    "progress_server": "progress_server.py.1",
    "unzip_noclobber": "unzip_noclobber.py.1",
}
SECTION5 = {
    "filededup-settings": "filededup-settings.5",
    "filededup-scoring-rules": "filededup-scoring-rules.5",
}
SECTION7 = {"filededup": "filededup.7"}

# Long options each tool must document (mirrors --help output of the tools).
EXPECTED_FLAGS = {
    "filededup": [
        "--storage", "--db", "--batch-size", "--config", "--output",
        "--progress-file", "--follow-symlinks", "--network-fs",
        "--stat-sync", "--io-retries", "--io-retry-delay-ms", "--no-hash",
        "--track-missing", "--threads", "--workflow-id", "--log-level",
        "--help",
    ],
    "metadata_extractor": [
        "--storage", "--db", "--input", "--output", "--out",
        "--batch-size", "--threads", "--max-batches",
        "--store-raw-metadata", "--no-geo-timezone", "--log-level",
        "--help",
    ],
    "duplicate_detector": [
        "--storage", "--db", "--inventory", "--input", "--metadata",
        "--output", "--progress-file", "--threads", "--exact-only",
        "--no-exact", "--no-images", "--no-videos", "--no-audio",
        "--image-algorithm", "--image-threshold",
        "--image-dhash-threshold", "--image-aspect-tolerance",
        "--video-duration-tolerance", "--video-frames",
        "--video-frame-threshold", "--no-video-audio-fp",
        "--audio-duration-tolerance", "--audio-fp-threshold", "--help",
    ],
    "duplicate_evaluator": [
        "--storage", "--db", "--groups", "--inventory", "--metadata",
        "--config", "--output", "--help",
    ],
    "file_organizer": [
        "--storage", "--db", "--inventory", "--recommendations",
        "--review-root", "--output", "--dry-run", "--log-level",
        "--help",
    ],
    "file_renamer": [
        "--storage", "--db", "--input", "--metadata", "--output",
        "--suggestions", "--date-source", "--lowercase", "--dry-run",
        "--fill-date-from-filename", "--no-rename", "--progress-file",
        "--log-level", "--no-geo-timezone", "--help",
    ],
    "reporter": [
        "--storage", "--db", "--inventory", "--metadata", "--groups",
        "--recommendations", "--operations", "--renames", "--list-files",
        "--format", "--missing", "--help",
    ],
    "json_to_db": [
        "--db", "--inventory", "--metadata", "--catalog", "--create",
        "--store-raw-metadata", "--batch-size", "--help",
    ],
    "db_to_json": ["--db", "--output", "--help"],
    "benchmark_catalog": [
        "--sizes", "--work-dir", "--lookups", "--json-max-rows",
        "--detector-max-rows", "--heap-iterations", "--output",
        "--markdown", "--keep", "--help",
    ],
    "display_metadata.py": [
        "--storage", "--db", "--input", "--offset", "--limit", "--path",
        "--sha256", "--help",
    ],
    "list_duplicates.py": [
        "--db", "--catalog", "--output", "--out", "--db-to-json",
        "--type", "--limit", "--zero-size", "--quiet", "--help",
    ],
    "progress_server.py": [
        "--progress-file", "--host", "--port", "--poll-ms",
        "--exit-on-complete", "--quiet", "--help",
    ],
    "unzip_noclobber.py": ["--help"],
    "jsonlogfmt": [
        "--level", "--logger", "--msg", "--fields", "--drop-other",
        "--color", "--no-color", "--help",
    ],
}

REQUIRED_SECTIONS = [".TH", ".SH NAME", ".SH DESCRIPTION", '.SH "SEE ALSO"']
SECTION1_REQUIRED = [".SH SYNOPSIS", ".SH OPTIONS", ".SH EXAMPLES",
                     '.SH "EXIT STATUS"']


def unescape(text):
    return text.replace("\\-", "-").replace("\\e", "\\").replace("\\&", "")


def main():
    failures = []

    def fail(msg):
        failures.append(msg)

    pages = {}
    for section, names in (("man1", SECTION1), ("man5", SECTION5),
                           ("man7", SECTION7)):
        for name, fname in names.items():
            path = MAN_ROOT / section / fname
            if not path.is_file():
                fail(f"missing manual page: {path.relative_to(REPO)}")
                continue
            pages[(section, name)] = path

    # .so aliases must exist and point at existing targets.
    for alias, target in ALIASES.items():
        stub = MAN_ROOT / "man1" / f"{alias}.1"
        if not stub.is_file():
            fail(f"missing .so alias: man/man1/{alias}.1")
            continue
        body = stub.read_text(encoding="utf-8")
        if body.strip() != f".so man1/{target}":
            fail(f"man/man1/{alias}.1: unexpected alias body: {body.strip()!r}")
        if not (MAN_ROOT / "man1" / target).is_file():
            fail(f"man/man1/{alias}.1: target man1/{target} does not exist")

    # Structural + flag-coverage checks (always run).
    for (section, name), path in sorted(pages.items()):
        text = path.read_text(encoding="utf-8")
        for marker in REQUIRED_SECTIONS:
            if marker not in text:
                fail(f"{path.relative_to(REPO)}: missing section marker {marker!r}")
        if section == "man1":
            for marker in SECTION1_REQUIRED:
                if marker not in text:
                    fail(f"{path.relative_to(REPO)}: missing {marker!r}")
        plain = unescape(text)
        if section == "man1":
            for flag in EXPECTED_FLAGS.get(name, []):
                if flag not in plain:
                    fail(f"{path.relative_to(REPO)}: option {flag} not documented")

    # groff / lexgrog checks (when available).
    groff = shutil.which("groff")
    if groff:
        for path in sorted(pages.values()):
            first = path.read_text(encoding="utf-8").splitlines()[0:1]
            args = [groff, "-man", "-Tutf8", "-ww", "-z"]
            if first and first[0].startswith("'\\\" t"):
                args.append("-t")
            args.append(str(path))
            res = subprocess.run(args, capture_output=True, text=True)
            if res.returncode != 0 or res.stderr.strip():
                fail(f"groff {path.relative_to(REPO)}: rc={res.returncode} "
                     f"stderr={res.stderr.strip()!r}")
    lexgrog = shutil.which("lexgrog")
    if lexgrog:
        for path in sorted(pages.values()):
            res = subprocess.run([lexgrog, str(path)], capture_output=True,
                                 text=True)
            if res.returncode != 0:
                fail(f"lexgrog {path.relative_to(REPO)}: rc={res.returncode} "
                     f"out={res.stdout.strip()!r} err={res.stderr.strip()!r}")

    # man-db resolution + rendering checks (when available).
    man = shutil.which("man")
    if man and MAN_ROOT.is_dir():
        lookups = [(name,) for name in SECTION1]
        lookups += [(alias,) for alias in ALIASES]
        lookups += [("5", name) for name in SECTION5]
        lookups += [("7", name) for name in SECTION7]
        for args in lookups:
            res = subprocess.run(
                [man, "-M", str(MAN_ROOT), "-w", *args],
                capture_output=True, text=True)
            if res.returncode != 0 or not res.stdout.strip():
                fail(f"man -M man -w {' '.join(args)}: rc={res.returncode} "
                     f"err={res.stderr.strip()!r}")
            res = subprocess.run(
                [man, "--warnings=all", "-M", str(MAN_ROOT), "-P", "cat", *args],
                capture_output=True, text=True)
            if (res.returncode != 0 or res.stderr.strip()
                    or not res.stdout.strip()
                    or "�" in res.stdout):
                fail(f"man render {' '.join(args)}: rc={res.returncode} "
                     f"stderr={res.stderr.strip()!r}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_manpages: {len(failures)} failure(s)", file=sys.stderr)
        return 1
    print(f"test_manpages: OK ({len(pages)} pages, "
          f"{len(ALIASES)} aliases checked)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
