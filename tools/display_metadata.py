#!/usr/bin/env python3
import argparse
import json
from tabulate import tabulate

def main():
    ap = argparse.ArgumentParser(description="Display file_metadata.json as a table")
    ap.add_argument("--input", default="file_metadata.json")
    ap.add_argument("--limit", type=int, default=None)
    args = ap.parse_args()

    with open(args.input) as f:
        data = json.load(f)

    rows = []
    for rec in data.get("files", []):
        m = rec.get("metadata") or {}
        rows.append([
            rec.get("file_id"),
            rec.get("category"),
            (rec.get("path") or "").split("/")[-1],
            m.get("width"),
            m.get("height"),
            m.get("date_time_original"),
            m.get("duration_seconds", m.get("duration")),
            m.get("title"),
            m.get("author") or m.get("make"),
        ])

    if args.limit:
        rows = rows[:args.limit]

    headers = ["file_id", "category", "filename", "width", "height", "date_time_original", "duration", "title", "author/make"]
    print(tabulate(rows, headers=headers, tablefmt="grid"))

if __name__ == "__main__":
    main()
