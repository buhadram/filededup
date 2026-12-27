#!/usr/bin/env python3
"""Serve a live HTML dashboard and JSON API for filededup tool progress."""

import argparse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import sys
import threading
import time
from urllib.parse import urlsplit


TERMINAL_STATUSES = frozenset({"completed", "completed_with_errors", "failed"})
EXIT_POLL_SECONDS = 0.5


DEFAULT_IDLE_STATUS = {
    "schema_version": "1.0",
    "tool": "file_scanner",
    "workflow_id": "",
    "status": "idle",
    "files_scanned": 0,
    "current_directory": "",
    "current_root": "",
    "errors": 0,
    "started_at": None,
    "updated_at": None,
    "elapsed_seconds": 0,
    "message": "Waiting for scan progress file.",
}


HTML_TEMPLATE = """<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>filededup Progress</title>
  <style>
    :root {
      color-scheme: light dark;
      --bg: #f6f7f9;
      --card: #ffffff;
      --border: #dfe3e8;
      --text: #182026;
      --muted: #5c7080;
      --mono-bg: #f0f2f5;
      --accent: #1d6feb;
      --ok: #1a7f37;
      --warn: #9a6700;
      --err: #cf222e;
      --idle: #5c7080;
      --active-bg: rgba(29, 111, 235, 0.12);
      --ok-bg: rgba(26, 127, 55, 0.12);
      --warn-bg: rgba(154, 103, 0, 0.14);
      --err-bg: rgba(207, 34, 46, 0.12);
      --idle-bg: rgba(92, 112, 128, 0.12);
    }

    @media (prefers-color-scheme: dark) {
      :root {
        --bg: #0f1419;
        --card: #161d24;
        --border: #2b3540;
        --text: #e6edf3;
        --muted: #8b9bb0;
        --mono-bg: #0d1117;
        --accent: #58a6ff;
        --ok: #3fb950;
        --warn: #d29922;
        --err: #f85149;
        --idle: #8b9bb0;
        --active-bg: rgba(88, 166, 255, 0.16);
        --ok-bg: rgba(63, 185, 80, 0.16);
        --warn-bg: rgba(210, 153, 34, 0.16);
        --err-bg: rgba(248, 81, 73, 0.16);
        --idle-bg: rgba(139, 155, 176, 0.16);
      }
    }

    * { box-sizing: border-box; }

    body {
      margin: 0;
      min-height: 100vh;
      font-family: system-ui, -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif;
      background: var(--bg);
      color: var(--text);
      display: flex;
      justify-content: center;
      padding: 32px 16px;
    }

    main {
      width: 100%;
      max-width: 760px;
    }

    .card {
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 12px;
      padding: 24px;
      box-shadow: 0 1px 3px rgba(0, 0, 0, 0.06);
    }

    header {
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
      flex-wrap: wrap;
      margin-bottom: 24px;
    }

    h1 {
      font-size: 1.25rem;
      font-weight: 650;
      margin: 0;
      letter-spacing: -0.01em;
    }

    .badge {
      display: inline-flex;
      align-items: center;
      gap: 8px;
      padding: 5px 12px;
      border-radius: 999px;
      font-size: 0.85rem;
      font-weight: 600;
      text-transform: lowercase;
      background: var(--idle-bg);
      color: var(--idle);
    }

    .badge .dot {
      width: 8px;
      height: 8px;
      border-radius: 50%;
      background: currentColor;
    }

    .badge.active {
      background: var(--active-bg);
      color: var(--accent);
    }

    .badge.active .dot {
      animation: pulse 1.25s ease-in-out infinite;
    }

    .badge.ok {
      background: var(--ok-bg);
      color: var(--ok);
    }

    .badge.warn {
      background: var(--warn-bg);
      color: var(--warn);
    }

    .badge.err {
      background: var(--err-bg);
      color: var(--err);
    }

    @keyframes pulse {
      0%, 100% { opacity: 1; }
      50% { opacity: 0.35; }
    }

    .metric-label {
      font-size: 0.8rem;
      font-weight: 600;
      text-transform: uppercase;
      letter-spacing: 0.05em;
      color: var(--muted);
      margin-bottom: 6px;
    }

    .files-count {
      font-size: 3rem;
      font-weight: 700;
      line-height: 1.1;
      font-variant-numeric: tabular-nums;
      margin: 0 0 16px 0;
    }

    .total-count {
      font-size: 1.25rem;
      font-weight: 500;
      color: var(--muted);
    }

    .progress-track {
      height: 8px;
      border-radius: 999px;
      background: var(--mono-bg);
      border: 1px solid var(--border);
      overflow: hidden;
      margin: 0 0 24px 0;
      display: none;
    }

    .progress-track.show {
      display: block;
    }

    .progress-bar {
      height: 100%;
      width: 0;
      background: var(--accent);
      transition: width 0.2s ease;
    }

    .meta-section[hidden] {
      display: none;
    }

    .dir-box {
      font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace;
      font-size: 0.92rem;
      background: var(--mono-bg);
      border: 1px solid var(--border);
      border-radius: 8px;
      padding: 12px 14px;
      min-height: 44px;
      word-break: break-all;
      overflow-wrap: anywhere;
      margin-bottom: 24px;
    }

    .meta-grid {
      display: grid;
      grid-template-columns: repeat(auto-fit, minmax(160px, 1fr));
      gap: 16px;
      padding-top: 16px;
      border-top: 1px solid var(--border);
    }

    .meta-value {
      font-size: 0.92rem;
      word-break: break-word;
      font-variant-numeric: tabular-nums;
    }

    .mono {
      font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace;
    }

    .notice {
      margin-top: 16px;
      padding: 10px 12px;
      border-radius: 8px;
      font-size: 0.88rem;
      background: var(--err-bg);
      color: var(--err);
      display: none;
    }

    .notice.show {
      display: block;
    }

    footer {
      margin-top: 16px;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
      flex-wrap: wrap;
      font-size: 0.85rem;
      color: var(--muted);
    }

    .controls {
      display: flex;
      align-items: center;
      gap: 12px;
    }

    button {
      font: inherit;
      font-size: 0.82rem;
      padding: 4px 10px;
      border-radius: 6px;
      border: 1px solid var(--border);
      background: var(--card);
      color: var(--text);
      cursor: pointer;
    }

    button:hover {
      border-color: var(--accent);
    }

    a {
      color: var(--accent);
      text-decoration: none;
    }

    a:hover {
      text-decoration: underline;
    }
  </style>
</head>
<body>
  <main>
    <div class="card">
      <header>
        <h1 id="page-title">filededup Progress</h1>
        <span id="status-badge" class="badge">
          <span class="dot"></span>
          <span id="status-text">idle</span>
        </span>
      </header>

      <div id="counter-label" class="metric-label">Files Scanned</div>
      <div class="files-count"><span id="files-scanned">0</span><span id="total-count" class="total-count"></span></div>
      <div id="progress-track" class="progress-track"><div id="progress-bar" class="progress-bar"></div></div>

      <div id="current-label" class="metric-label">Current Subdirectory</div>
      <div id="current-directory" class="dir-box">—</div>

      <div class="meta-grid">
        <div>
          <div class="metric-label">Tool</div>
          <div id="tool-name" class="meta-value">File Scanner</div>
        </div>
        <div id="root-section" class="meta-section">
          <div class="metric-label">Root</div>
          <div id="current-root" class="meta-value mono">—</div>
        </div>
        <div id="groups-section" class="meta-section" hidden>
          <div class="metric-label">Duplicate Groups</div>
          <div id="groups-found" class="meta-value">0</div>
        </div>
        <div>
          <div class="metric-label">Errors</div>
          <div id="error-count" class="meta-value">0</div>
        </div>
        <div>
          <div class="metric-label">Elapsed</div>
          <div id="elapsed" class="meta-value">0.0s</div>
        </div>
        <div>
          <div class="metric-label">Updated</div>
          <div id="updated-at" class="meta-value">—</div>
        </div>
        <div>
          <div class="metric-label">Workflow ID</div>
          <div id="workflow-id" class="meta-value mono">—</div>
        </div>
      </div>

      <div id="notice" class="notice" role="status"></div>
    </div>

    <footer>
      <span id="poll-info">Polling /api/status every __POLL_MS__ ms</span>
      <div class="controls">
        <button id="toggle-btn" type="button">Pause</button>
        <a href="/api/status">JSON API</a>
      </div>
    </footer>
  </main>

  <script>
    const POLL_MS = __POLL_MS__;
    let paused = false;
    let timerId = null;

    const statusBadge = document.getElementById("status-badge");
    const statusText = document.getElementById("status-text");
    const pageTitleEl = document.getElementById("page-title");
    const counterLabelEl = document.getElementById("counter-label");
    const filesScannedEl = document.getElementById("files-scanned");
    const totalCountEl = document.getElementById("total-count");
    const progressTrackEl = document.getElementById("progress-track");
    const progressBarEl = document.getElementById("progress-bar");
    const currentLabelEl = document.getElementById("current-label");
    const currentDirEl = document.getElementById("current-directory");
    const toolNameEl = document.getElementById("tool-name");
    const rootSectionEl = document.getElementById("root-section");
    const currentRootEl = document.getElementById("current-root");
    const groupsSectionEl = document.getElementById("groups-section");
    const groupsFoundEl = document.getElementById("groups-found");
    const errorCountEl = document.getElementById("error-count");
    const elapsedEl = document.getElementById("elapsed");
    const updatedAtEl = document.getElementById("updated-at");
    const workflowIdEl = document.getElementById("workflow-id");
    const noticeEl = document.getElementById("notice");
    const pollInfoEl = document.getElementById("poll-info");
    const toggleBtn = document.getElementById("toggle-btn");

    const numFmt = new Intl.NumberFormat();

    function statusClass(status) {
      if (status === "completed") return "ok";
      if (status === "completed_with_errors") return "warn";
      if (status === "failed" || status === "error") return "err";
      if (status === "idle") return "";
      return "active";
    }

    function toolLabel(tool) {
      if (tool === "file_scanner") return "File Scanner";
      if (tool === "duplicate_detector") return "Duplicate Detector";
      return tool || "Tool";
    }

    function finiteNumber(value) {
      if (value === null || value === undefined || value === "") return null;
      const number = Number(value);
      return Number.isFinite(number) ? number : null;
    }

    function formatElapsed(sec) {
      const n = Number(sec);
      if (!Number.isFinite(n) || n < 0) return "0.0s";
      if (n < 60) return n.toFixed(1) + "s";
      const mins = Math.floor(n / 60);
      const rem = (n % 60).toFixed(0).padStart(2, "0");
      if (mins < 60) return mins + "m " + rem + "s";
      const hrs = Math.floor(mins / 60);
      const rmins = String(mins % 60).padStart(2, "0");
      return hrs + "h " + rmins + "m " + rem + "s";
    }

    function setNotice(msg) {
      if (msg) {
        noticeEl.textContent = msg;
        noticeEl.classList.add("show");
      } else {
        noticeEl.textContent = "";
        noticeEl.classList.remove("show");
      }
    }

    function render(data) {
      const status = typeof data.status === "string" ? data.status : "idle";
      statusBadge.className = "badge " + statusClass(status);
      statusText.textContent = status;

      const count = finiteNumber(data.items_done) ?? finiteNumber(data.files_scanned) ?? 0;
      const total = finiteNumber(data.items_total);
      counterLabelEl.textContent = data.counter_label || "Files Scanned";
      filesScannedEl.textContent = numFmt.format(count);
      totalCountEl.textContent = total !== null && total > 0 ? " / " + numFmt.format(total) : "";
      const showProgress = total !== null && total > 0;
      progressTrackEl.classList.toggle("show", showProgress);
      progressBarEl.style.width = showProgress ? Math.min(100, Math.max(0, count * 100 / total)) + "%" : "0";

      currentLabelEl.textContent = data.current_label || "Current Subdirectory";
      currentDirEl.textContent = data.current_item || data.current_directory || "—";
      const label = toolLabel(data.tool);
      toolNameEl.textContent = label;
      pageTitleEl.textContent = "filededup " + label + " Progress";
      currentRootEl.textContent = data.current_root || "—";
      rootSectionEl.hidden = !data.current_root;

      const groups = finiteNumber(data.groups_found);
      groupsSectionEl.hidden = groups === null;
      groupsFoundEl.textContent = groups === null ? "0" : numFmt.format(groups);

      const errs = finiteNumber(data.errors) ?? 0;
      errorCountEl.textContent = Number.isFinite(errs) ? numFmt.format(errs) : "0";
      elapsedEl.textContent = formatElapsed(data.elapsed_seconds);
      updatedAtEl.textContent = data.updated_at || "—";
      workflowIdEl.textContent = data.workflow_id || "—";
      setNotice("");
    }

    async function refresh() {
      try {
        const res = await fetch("/api/status", { cache: "no-store" });
        const payload = await res.json();
        if (!res.ok) {
          render(payload);
          setNotice(payload.error || ("Status endpoint returned HTTP " + res.status));
          return;
        }
        render(payload);
      } catch (err) {
        setNotice("Unable to reach /api/status: " + err.message);
      }
    }

    function startPolling() {
      if (timerId !== null) clearInterval(timerId);
      timerId = setInterval(refresh, POLL_MS);
      pollInfoEl.textContent = "Polling /api/status every " + POLL_MS + " ms";
      toggleBtn.textContent = "Pause";
    }

    function stopPolling() {
      if (timerId !== null) {
        clearInterval(timerId);
        timerId = null;
      }
      pollInfoEl.textContent = "Polling paused";
      toggleBtn.textContent = "Resume";
    }

    toggleBtn.addEventListener("click", () => {
      paused = !paused;
      if (paused) {
        stopPolling();
      } else {
        refresh();
        startPolling();
      }
    });

    refresh();
    startPolling();
  </script>
</body>
</html>
"""


def read_progress_status(progress_path: Path):
    """Return (http_status, payload_dict) for the current progress file."""
    if not progress_path.exists():
        return HTTPStatus.OK, dict(DEFAULT_IDLE_STATUS)

    try:
        raw = progress_path.read_text(encoding="utf-8")
        data = json.loads(raw)
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        return (
            HTTPStatus.SERVICE_UNAVAILABLE,
            {
                "schema_version": "1.0",
                "tool": "file_scanner",
                "status": "error",
                "files_scanned": 0,
                "current_directory": "",
                "error": f"Failed to read progress file '{progress_path}': {exc}",
            },
        )

    if not isinstance(data, dict):
        return (
            HTTPStatus.SERVICE_UNAVAILABLE,
            {
                "schema_version": "1.0",
                "tool": "file_scanner",
                "status": "error",
                "files_scanned": 0,
                "current_directory": "",
                "error": f"Progress file '{progress_path}' must contain a JSON object",
            },
        )

    payload = dict(DEFAULT_IDLE_STATUS)
    payload.pop("message", None)
    payload.update(data)
    return HTTPStatus.OK, payload


def _status_identity(payload):
    return (payload.get("workflow_id"), payload.get("updated_at"), payload.get("status"))


def start_exit_watcher(progress_path: Path, server):
    """Shut the server down once a post-startup run reaches a terminal status.

    A terminal status already present when the server starts (stale progress
    file from an earlier run) does not by itself trigger an exit: the watcher
    waits until it has either seen an active status or observed the progress
    file change to a different terminal state.
    """

    def watch():
        _, initial = read_progress_status(progress_path)
        initial_identity = _status_identity(initial)
        seen_active = initial.get("status") not in TERMINAL_STATUSES | {"idle", "error", None}
        while True:
            time.sleep(EXIT_POLL_SECONDS)
            http_status, payload = read_progress_status(progress_path)
            if http_status != HTTPStatus.OK:
                continue
            status = payload.get("status")
            if status in TERMINAL_STATUSES:
                if seen_active or _status_identity(payload) != initial_identity:
                    print(
                        f"Progress status '{status}' reached; exiting (--exit-on-complete).",
                        flush=True,
                    )
                    server.shutdown()
                    return
            elif status not in (None, "idle", "error"):
                seen_active = True

    thread = threading.Thread(target=watch, name="exit-on-complete-watcher", daemon=True)
    thread.start()
    return thread


def make_handler(progress_path: Path, poll_ms: int, quiet: bool):
    html_bytes = HTML_TEMPLATE.replace("__POLL_MS__", str(poll_ms)).encode("utf-8")

    class ProgressHandler(BaseHTTPRequestHandler):
        def _send_bytes(self, status: HTTPStatus, body: bytes, content_type: str, head_only: bool):
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            if not head_only:
                self.wfile.write(body)

        def _send_json(self, status: HTTPStatus, payload: dict, head_only: bool):
            body = (json.dumps(payload, indent=2) + "\n").encode("utf-8")
            self._send_bytes(status, body, "application/json; charset=utf-8", head_only)

        def _handle(self, head_only: bool):
            path = urlsplit(self.path).path
            if path in ("/", "/index.html"):
                self._send_bytes(HTTPStatus.OK, html_bytes, "text/html; charset=utf-8", head_only)
                return
            if path == "/api/status":
                status, payload = read_progress_status(progress_path)
                self._send_json(status, payload, head_only)
                return
            if path == "/healthz":
                self._send_json(HTTPStatus.OK, {"ok": True}, head_only)
                return
            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Not found", "path": path}, head_only)

        def do_GET(self):  # noqa: N802
            self._handle(head_only=False)

        def do_HEAD(self):  # noqa: N802
            self._handle(head_only=True)

        def log_message(self, fmt, *args):
            if not quiet:
                super().log_message(fmt, *args)

    return ProgressHandler


def parse_args(argv):
    parser = argparse.ArgumentParser(
        description="Serve a monitoring website and JSON API for filededup tool progress."
    )
    parser.add_argument(
        "--progress-file",
        default="scan_progress.json",
        help="Path to a JSON progress file written by 'filededup' or 'duplicate_detector' (default: scan_progress.json)",
    )
    parser.add_argument(
        "--host",
        default="127.0.0.1",
        help="Address to bind to (default: 127.0.0.1)",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=8080,
        help="TCP port to listen on (default: 8080)",
    )
    parser.add_argument(
        "--poll-ms",
        type=int,
        default=1000,
        help="Browser polling interval in milliseconds (default: 1000, minimum: 200)",
    )
    parser.add_argument(
        "--exit-on-complete",
        action="store_true",
        help=(
            "Exit automatically once the progress file reports a terminal status "
            "(completed, completed_with_errors, or failed) for a run that starts "
            "after this server; a stale terminal status left by an earlier run "
            "does not by itself cause an exit"
        ),
    )
    parser.add_argument(
        "--quiet",
        action="store_true",
        help="Suppress per-request access logs",
    )
    args = parser.parse_args(argv)
    if args.port < 1 or args.port > 65535:
        parser.error("--port must be between 1 and 65535")
    if args.poll_ms < 200:
        parser.error("--poll-ms must be at least 200")
    return args


def create_server(progress_file: Path, host: str, port: int, poll_ms: int = 1000, quiet: bool = False, exit_on_complete: bool = False):
    handler = make_handler(progress_file, poll_ms, quiet)
    server = ThreadingHTTPServer((host, port), handler)
    server.daemon_threads = True
    if exit_on_complete:
        start_exit_watcher(progress_file, server)
    return server


def main(argv=None):
    args = parse_args(argv if argv is not None else sys.argv[1:])
    progress_path = Path(args.progress_file)
    try:
        server = create_server(progress_path, args.host, args.port, args.poll_ms, args.quiet, args.exit_on_complete)
    except OSError as exc:
        print(f"Failed to bind {args.host}:{args.port}: {exc}", file=sys.stderr)
        return 1

    print(
        f"Serving filededup progress monitor on http://{args.host}:{args.port}/ "
        f"(progress file: {progress_path})",
        flush=True,
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down progress monitor.", flush=True)
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
