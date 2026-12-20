#!/usr/bin/env python3
"""Display file metadata from an LMDB catalog (default) or JSON manifest."""

import argparse
import hashlib
import json
import os
import struct
import sys

try:
    from tabulate import tabulate
except ImportError:
    tabulate = None


CATEGORY_NAMES = {
    0: "other",
    1: "image",
    2: "video",
    3: "audio",
    4: "document",
}

META_STATE_NAMES = {
    0: "pending",
    1: "done",
    2: "error",
    3: "skipped",
}


def _read_str(buf, offset):
    (length,) = struct.unpack_from("<I", buf, offset)
    offset += 4
    end = offset + length
    return buf[offset:end].decode("utf-8", errors="replace"), end


def decode_file_record(buf):
    ver, flags = struct.unpack_from("<HH", buf, 0)
    offset = 4
    (
        file_id,
        size_bytes,
        device_id,
        inode,
        mtime_ns,
        ctime_ns,
        permissions,
        category,
        scan_status,
        meta_state,
        hash_state,
    ) = struct.unpack_from("<QQQQqqIBBBB", buf, offset)
    offset += struct.calcsize("<QQQQqqIBBBB")
    full_sha256 = buf[offset : offset + 32]
    offset += 32
    partial_sha256 = buf[offset : offset + 32]
    offset += 32
    phash, dhash = struct.unpack_from("<QQ", buf, offset)
    offset += 16
    path, _ = _read_str(buf, offset)
    has_full_sha = (flags & (1 << 1)) != 0
    return {
        "file_id": file_id,
        "size_bytes": size_bytes,
        "category": CATEGORY_NAMES.get(category, "other"),
        "metadata_state": META_STATE_NAMES.get(meta_state, "unknown"),
        "sha256": full_sha256.hex() if has_full_sha else None,
        "path": path,
    }


def decode_media_metadata(buf):
    ver, flags = struct.unpack_from("<HH", buf, 0)
    offset = 4
    has_duration = (flags & (1 << 0)) != 0
    (
        file_id,
        width,
        height,
        duration_seconds,
        frame_rate,
        audio_bitrate,
        sample_rate,
        non_null_count,
        total_count,
    ) = struct.unpack_from("<QiiddqiHH", buf, offset)
    offset += struct.calcsize("<QiiddqiHH")
    strings = {}
    for name in (
        "raw_source",
        "date_time_original",
        "date_timezone_status",
        "video_codec",
        "audio_codec",
        "camera_make",
        "camera_model",
        "title",
        "artist",
        "album",
        "author",
    ):
        strings[name], offset = _read_str(buf, offset)
    return {
        "width": width or None,
        "height": height or None,
        "duration_seconds": duration_seconds if has_duration else None,
        "date_time_original": strings["date_time_original"] or None,
        "title": strings["title"] or None,
        "author": strings["author"] or None,
        "camera_make": strings["camera_make"] or None,
    }


def render_table(rows, headers):
    if tabulate is not None:
        print(tabulate(rows, headers=headers, tablefmt="grid"))
        return
    print("\t".join(headers))
    for r in rows:
        print("\t".join("" if v is None else str(v) for v in r))


def display_lmdb(args):
    db_path = args.db
    data_mdb = os.path.join(db_path, "data.mdb")
    if not os.path.isdir(db_path) or not os.path.isfile(data_mdb):
        print(
            f"Cannot open LMDB catalog '{db_path}': directory or data.mdb missing. "
            f"Initialize it explicitly with: filededup catalog init --db {db_path}",
            file=sys.stderr,
        )
        return 1

    try:
        import lmdb
    except ImportError:
        print(
            "Python 'lmdb' module is not installed. Install python3-lmdb or use --storage json.",
            file=sys.stderr,
        )
        return 2

    try:
        env = lmdb.open(db_path, readonly=True, create=False, max_dbs=32, lock=False)
    except Exception as exc:
        print(f"Cannot open LMDB catalog '{db_path}': {exc}", file=sys.stderr)
        return 1

    with env:
        db_files = env.open_db(b"files", create=False, integerkey=True)
        db_meta = env.open_db(b"metadata", create=False, integerkey=True)
        db_by_path = env.open_db(
            b"by_path", create=False, dupsort=True, dupfixed=True, integerdup=True
        )
        db_by_sha = env.open_db(
            b"by_sha256", create=False, dupsort=True, dupfixed=True, integerdup=True
        )

        rows = []
        with env.begin(write=False) as txn:
            def append_for_id(fid):
                k = struct.pack("<Q", fid)
                fbuf = txn.get(k, db=db_files)
                if not fbuf:
                    return
                frec = decode_file_record(fbuf)
                if args.path and frec["path"] != args.path:
                    return
                mbuf = txn.get(k, db=db_meta)
                m = decode_media_metadata(mbuf) if mbuf else {}
                rows.append([
                    frec["file_id"],
                    frec["category"],
                    os.path.basename(frec["path"]),
                    m.get("width"),
                    m.get("height"),
                    m.get("date_time_original"),
                    m.get("duration_seconds"),
                    m.get("title"),
                    m.get("author") or m.get("camera_make"),
                    (frec["sha256"] or "")[:12] or None,
                    frec["metadata_state"],
                ])

            if args.path:
                pkey = hashlib.sha256(args.path.encode("utf-8")).digest()
                cur = txn.cursor(db_by_path)
                if cur.set_key(pkey):
                    for val in cur.iternext_dup():
                        (fid,) = struct.unpack("<Q", val)
                        append_for_id(fid)
            elif args.sha256:
                try:
                    skey = bytes.fromhex(args.sha256.strip())
                except ValueError:
                    print(f"Invalid --sha256 hex digest: {args.sha256}", file=sys.stderr)
                    return 2
                if len(skey) != 32:
                    print("Invalid --sha256 length: expected 64 hex characters", file=sys.stderr)
                    return 2
                cur = txn.cursor(db_by_sha)
                if cur.set_key(skey):
                    for val in cur.iternext_dup():
                        (fid,) = struct.unpack("<Q", val)
                        append_for_id(fid)
            else:
                cur = txn.cursor(db_files)
                skipped = 0
                for _, fbuf in cur:
                    if skipped < args.offset:
                        skipped += 1
                        continue
                    if args.limit is not None and len(rows) >= args.limit:
                        break
                    frec = decode_file_record(fbuf)
                    k = struct.pack("<Q", frec["file_id"])
                    mbuf = txn.get(k, db=db_meta)
                    m = decode_media_metadata(mbuf) if mbuf else {}
                    rows.append([
                        frec["file_id"],
                        frec["category"],
                        os.path.basename(frec["path"]),
                        m.get("width"),
                        m.get("height"),
                        m.get("date_time_original"),
                        m.get("duration_seconds"),
                        m.get("title"),
                        m.get("author") or m.get("camera_make"),
                        (frec["sha256"] or "")[:12] or None,
                        frec["metadata_state"],
                    ])

            if args.path or args.sha256:
                rows = rows[args.offset :]
                if args.limit is not None:
                    rows = rows[: args.limit]

    headers = [
        "file_id",
        "category",
        "filename",
        "width",
        "height",
        "date_time_original",
        "duration",
        "title",
        "author/make",
        "sha256",
        "meta_state",
    ]
    render_table(rows, headers)
    return 0


def display_json(args):
    with open(args.input, "r", encoding="utf-8") as f:
        data = json.load(f)

    rows = []
    for rec in data.get("files", []):
        if args.path and rec.get("path") != args.path:
            continue
        if args.sha256 and (rec.get("sha256") or "").lower() != args.sha256.strip().lower():
            continue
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
            (rec.get("sha256") or "")[:12] or None,
            rec.get("metadata_status"),
        ])

    rows = rows[args.offset :]
    if args.limit is not None:
        rows = rows[: args.limit]

    headers = [
        "file_id",
        "category",
        "filename",
        "width",
        "height",
        "date_time_original",
        "duration",
        "title",
        "author/make",
        "sha256",
        "meta_state",
    ]
    render_table(rows, headers)
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="Display file metadata from an LMDB catalog (default) or JSON manifest"
    )
    ap.add_argument("--storage", choices=["lmdb", "json"], default="lmdb")
    ap.add_argument("--db", default="filededup.lmdb")
    ap.add_argument("--input", default="file_metadata.json")
    ap.add_argument("--offset", type=int, default=0)
    ap.add_argument("--limit", type=int, default=None)
    ap.add_argument("--path", default=None)
    ap.add_argument("--sha256", default=None)
    args = ap.parse_args()

    if args.offset < 0:
        print("--offset must be >= 0", file=sys.stderr)
        return 2
    if args.limit is not None and args.limit < 0:
        print("--limit must be >= 0", file=sys.stderr)
        return 2

    if args.storage == "lmdb":
        return display_lmdb(args)
    return display_json(args)


if __name__ == "__main__":
    sys.exit(main())
