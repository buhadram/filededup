#!/usr/bin/env python3
"""Functional tests for tools/jsonlogfmt."""

import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
TOOL = REPO / "tools" / "jsonlogfmt"

LOG_LINE = (
    '{"ts":"2026-12-31T08:02:47Z","level":"INFO",'
    '"logger":"filededup.scanner","msg":"Starting scan","roots":2,"threads":"auto"}'
)


def run(args, stdin=None):
    return subprocess.run(
        [sys.executable, str(TOOL), *args],
        input=stdin,
        capture_output=True,
        text=True,
    )


def main():
    failures = []

    def check(name, cond, detail=""):
        if cond:
            print("ok: {}".format(name))
        else:
            failures.append(name)
            print("FAIL: {} {}".format(name, detail))

    # 1. Happy path: one JSON log line from stdin.
    r = run([], stdin=LOG_LINE + "\n")
    check(
        "happy_path",
        r.returncode == 0
        and r.stdout
        == "[2026-12-31T08:02:47Z] [INFO] [filededup.scanner] Starting scan\n",
        repr(r.stdout),
    )

    # 2. File argument.
    logfile = REPO / "build" / "jsonlogfmt_test.log"
    logfile.write_text(LOG_LINE + "\n", encoding="utf-8")
    r = run([str(logfile)])
    check(
        "file_argument",
        r.returncode == 0
        and r.stdout
        == "[2026-12-31T08:02:47Z] [INFO] [filededup.scanner] Starting scan\n",
        repr(r.stdout),
    )
    logfile.unlink()

    # 3. --level filters below-severity records.
    r = run(["--level", "warn"], stdin=LOG_LINE + "\n")
    check("level_filter", r.returncode == 0 and r.stdout == "", repr(r.stdout))

    # 4. --logger substring filter.
    r = run(["--logger", "renamer"], stdin=LOG_LINE + "\n")
    check("logger_filter", r.stdout == "", repr(r.stdout))
    r = run(["--logger", "scanner"], stdin=LOG_LINE + "\n")
    check("logger_match", "filededup.scanner" in r.stdout, repr(r.stdout))

    # 5. --msg substring filter.
    r = run(["--msg", "Starting"], stdin=LOG_LINE + "\n")
    check("msg_match", "Starting scan" in r.stdout, repr(r.stdout))
    r = run(["--msg", "nope"], stdin=LOG_LINE + "\n")
    check("msg_filter", r.stdout == "", repr(r.stdout))

    # 6. --fields appends extra fields.
    r = run(["--fields"], stdin=LOG_LINE + "\n")
    check(
        "fields",
        r.stdout
        == "[2026-12-31T08:02:47Z] [INFO] [filededup.scanner] Starting scan roots=2 threads=auto\n",
        repr(r.stdout),
    )

    # 7. Non-log lines pass through by default.
    r = run([], stdin="not json at all\n" + LOG_LINE + "\n")
    check(
        "pass_through",
        r.stdout.startswith("not json at all\n")
        and "Starting scan" in r.stdout,
        repr(r.stdout),
    )

    # 8. --drop-other discards non-log lines.
    r = run(["--drop-other"], stdin="not json at all\n" + LOG_LINE + "\n")
    check(
        "drop_other",
        "not json" not in r.stdout and "Starting scan" in r.stdout,
        repr(r.stdout),
    )

    # 9. A message with a quote and UTF-8 is parsed and rendered verbatim.
    quoted = (
        '{"ts":"2026-12-31T08:03:07Z","level":"ERROR",'
        '"logger":"metadata_extractor","msg":"exiftool failed: caf\u00e9 \'q\'"}'
    )
    r = run([], stdin=quoted + "\n")
    check(
        "quoted_utf8",
        r.stdout
        == "[2026-12-31T08:03:07Z] [ERROR] [metadata_extractor] exiftool failed: caf\u00e9 'q'\n",
        repr(r.stdout),
    )

    # 10. --help exits 0 and prints options.
    r = run(["--help"])
    check(
        "help",
        r.returncode == 0 and "--drop-other" in r.stdout and "--level" in r.stdout,
        repr(r.stdout),
    )

    # 11. Missing input file is an error (exit 1) with a message.
    r = run(["/nonexistent/jsonlogfmt-missing.log"])
    check(
        "missing_file",
        r.returncode == 1 and "jsonlogfmt:" in r.stderr,
        "rc={} stderr={}".format(r.returncode, r.stderr),
    )

    if failures:
        print("test_jsonlogfmt: {} failure(s)".format(len(failures)), file=sys.stderr)
        return 1
    print("test_jsonlogfmt: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
