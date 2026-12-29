#!/usr/bin/env python3
"""Convert a Markdown document to plain text (ASCII, ~80 columns).

Usage (from the repository root):
    python3 misc/markdown_to_text.py
    python3 misc/markdown_to_text.py README.md README.txt

README.md is the authoritative document; README.txt is always a product
of it, never the other way around. The build regenerates README.txt on
every build (make / cmake --build) whenever README.md changes -- with
pandoc when it is installed on the host, otherwise with this script
(retained as the fallback); run it by hand with:

    python3 misc/markdown_to_text.py

Conversion rules: headings underlined with a '#' line (level 1), an '='
line (level 2), or a '-' line (level 3 and below);
internal anchor links keep only their text, external links render as
"text <url>"; tables render as bordered ASCII boxes with wrapped,
padded columns fitted to 80 columns; blockquotes indent by four spaces;
code blocks are copied verbatim indented by four spaces; Markdown emphasis/backticks are stripped while
<placeholder> arguments are preserved; code blocks are copied verbatim;
non-ASCII punctuation is mapped to ASCII equivalents.
"""

import html
import re
import sys
import textwrap
from pathlib import Path

CHARMAP = {
    "\u26a0\ufe0f": "", "\u26a0": "", "\ufe0f": "",
    "\u2192": "->", "\u00d7": "x", "\u201c": '"', "\u201d": '"',
    "\u2018": "'", "\u2019": "'", "\u2013": "-", "\u2014": "-",
    "\u2264": "<=", "\u2265": ">=", "\u2212": "-",
}


def ascii_only(s):
    for k, v in CHARMAP.items():
        s = s.replace(k, v)
    return s.encode("ascii", "replace").decode("ascii")


def inline(s):
    s = html.unescape(s)

    def link_repl(m):
        text, url = m.group(1), m.group(2)
        if url.startswith("#"):
            return text
        if url.startswith(("http://", "https://")):
            return f"{text} <{url}>" if text != url else url
        return f"{text} ({url})"

    s = re.sub(r"!?\[([^\]]*)\]\(([^)]+)\)", link_repl, s)
    s = re.sub(r"\*\*([^*]+)\*\*", r"\1", s)
    s = re.sub(r"`([^`]+)`", r"\1", s)
    s = re.sub(r"(?<![\w*])\*([^*\n]+)\*(?![\w*])", r"\1", s)
    # Drop real HTML tags only (<br>, <img ...>, </...>); keep
    # <placeholder> arguments and autolinks intact.
    s = re.sub(r"</?(br|img|div|span|p|hr)( [^>]*)?/?>", "", s, flags=re.I)
    return ascii_only(s)


def is_table_row(line):
    return line.lstrip().startswith("|") and line.rstrip().endswith("|")


def render_table(rows, aligns):
    """Render a Markdown table as a bordered ASCII box fitted to 80 cols.

    rows: cell lists, already inline-formatted (header first).
    aligns: 'l'/'r'/'c' per column, from the separator row.
    Column widths start at the widest cell and shrink widest-first
    until the box fits; cell text wraps inside its column."""
    if not rows:
        return []
    ncols = max(len(r) for r in rows)
    rows = [r + [""] * (ncols - len(r)) for r in rows]
    aligns = (aligns + ["l"] * ncols)[:ncols]

    overhead = (ncols + 1) + 2 * ncols  # '|' borders + one space each side
    avail = max(80 - overhead, ncols * 3)
    widths = [max(len(cell) for cell in (r[c] for r in rows)) for c in range(ncols)]
    while sum(widths) > avail:
        widest = max(range(ncols), key=lambda c: widths[c])
        if widths[widest] <= 3:
            break
        widths[widest] -= 1

    border = "+" + "+".join("-" * (w + 2) for w in widths) + "+"

    def fmt_row(cells):
        wrapped = []
        for c in range(ncols):
            cell_lines = textwrap.wrap(cells[c], width=widths[c]) or [""]
            wrapped.append(cell_lines)
        height = max(len(w) for w in wrapped)
        lines = []
        for ln in range(height):
            parts = []
            for c in range(ncols):
                text = wrapped[c][ln] if ln < len(wrapped[c]) else ""
                if aligns[c] == "r":
                    text = text.rjust(widths[c])
                elif aligns[c] == "c":
                    text = text.center(widths[c])
                else:
                    text = text.ljust(widths[c])
                parts.append(f" {text} ")
            lines.append("|" + "|".join(parts) + "|")
        return lines

    out = [border]
    out.extend(fmt_row(rows[0]))
    out.append(border)
    for r in rows[1:]:
        out.extend(fmt_row(r))
    out.append(border)
    return out


def convert(lines):
    out = []
    para = []
    in_fence = False

    def flush_para():
        if para:
            text = inline(" ".join(x.strip() for x in para))
            out.extend(textwrap.wrap(text, width=80) or [""])
            para.clear()

    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.strip()

        if stripped.startswith("```"):
            flush_para()
            in_fence = not in_fence
            if in_fence:
                out.append("")
            i += 1
            continue
        if in_fence:
            # Indent code by four spaces (blank lines stay empty).
            out.append("    " + line.rstrip() if line.strip() else "")
            i += 1
            continue

        m = re.match(r"^(#{1,6})\s+(.*?)\s*$", line)
        if m:
            flush_para()
            level = len(m.group(1))
            title = inline(m.group(2))
            if out:
                # Insert a blank line before a new section heading
                # (an extra one for top-level sections), regardless of
                # how the preceding block ended.
                while out and out[-1] == "":
                    out.pop()
                out.append("")
                if level <= 2:
                    out.append("")
            out.append(title)
            if level == 1:
                out.append("#" * len(title))
            elif level == 2:
                out.append("=" * len(title))
            else:
                out.append("-" * len(title))
            out.append("")
            i += 1
            continue

        if is_table_row(line):
            flush_para()
            raw_rows = []
            while i < len(lines) and is_table_row(lines[i]):
                raw_rows.append(lines[i])
                i += 1
            aligns = ["l"] * 0
            parsed = []
            for raw in raw_rows:
                cells = [c.strip() for c in raw.strip().strip("|").split("|")]
                if cells and all(re.fullmatch(r":?-{2,}:?", c or "-") for c in cells):
                    aligns = [
                        "c" if c.startswith(":") and c.endswith(":")
                        else "r" if c.endswith(":")
                        else "l"
                        for c in cells
                    ]
                    continue
                parsed.append([inline(c) for c in cells])
            out.extend(render_table(parsed, aligns))
            continue

        if stripped.startswith(">"):
            flush_para()
            block = []
            while i < len(lines) and lines[i].strip().startswith(">"):
                block.append(re.sub(r"^\s*>\s?", "", lines[i]))
                i += 1
            text = inline(" ".join(x.strip() for x in block))
            prefix = "    "
            wrapped = textwrap.wrap(text, width=80, initial_indent=prefix,
                                    subsequent_indent=prefix) or [prefix]
            out.extend(wrapped)
            out.append("")
            continue

        lm = re.match(r"^(\s*)([-*+]|\d+[.)])\s+(.*)$", line)
        if lm:
            flush_para()
            indent, marker, body = lm.group(1), lm.group(2), lm.group(3)
            first_prefix = indent + marker + " "
            text = inline(body)
            # Continuation lines belong to this item until blank/next item.
            j = i + 1
            cont = []
            while j < len(lines):
                nxt = lines[j]
                if nxt.strip() == "" or re.match(r"^#{1,6}\s", nxt) or \
                   re.match(r"^\s*([-*+]|\d+[.)])\s+", nxt) or \
                   nxt.lstrip().startswith("```") or is_table_row(nxt):
                    break
                cont.append(nxt.strip())
                j += 1
            if cont:
                text = text + " " + " ".join(cont)
                i = j
            wrapped = textwrap.wrap(
                text, width=80, initial_indent=first_prefix,
                subsequent_indent=" " * len(first_prefix)) or [first_prefix]
            out.extend(wrapped)
            i += 1
            continue

        if stripped == "":
            flush_para()
            if out and out[-1] != "":
                out.append("")
            i += 1
            continue

        para.append(line)
        i += 1

    flush_para()

    clean = []
    for line in out:
        line = line.rstrip()
        if line == "":
            # Preserve blank-line separators, collapsing runs of 3+ to 2.
            if clean and not (len(clean) >= 2 and clean[-1] == "" and clean[-2] == ""):
                clean.append(line)
        else:
            clean.append(line)
    while clean and clean[-1] == "":
        clean.pop()
    return clean


def main(argv):
    src = Path(argv[1]) if len(argv) > 1 else Path("README.md")
    dst = Path(argv[2]) if len(argv) > 2 else Path("README.txt")
    if not src.is_file():
        print(f"error: input not found: {src}", file=sys.stderr)
        return 1
    lines = convert(src.read_text(encoding="utf-8").splitlines())
    dst.write_text("\n".join(lines) + "\n", encoding="ascii")
    print(f"wrote {dst}: {len(lines)} lines (from {src})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
