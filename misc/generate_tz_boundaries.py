#!/usr/bin/env python3
"""Convert timezone-boundary-builder polygons to filededup's tzdata.txt.

Download combined.geojson from
https://github.com/evansiroky/timezone-boundary-builder (release assets,
e.g. timezones.geojson.zip), unzip, then run:

    python3 misc/generate_tz_boundaries.py combined.geojson tzdata.txt

Install the result with:
    cmake -S . -B build -DFILEDUP_TZDATA_FILE=/path/to/tzdata.txt
    cmake --install build          # -> <prefix>/share/filededup/tzdata/tzdata.txt

Output format (consumed by core/geo_timezone.cpp):
    FILEDEDUP-TZDATA 1
    ZONE\t<tzid>\t<minlat> <minlon> <maxlat> <maxlon>
    RING\tOUTER|HOLE\t<lon>,<lat> [<lon>,<lat> ...]
"""

import json
import sys
from pathlib import Path


def ring_bounds(ring):
    lons = [p[0] for p in ring]
    lats = [p[1] for p in ring]
    return min(lats), min(lons), max(lats), max(lons)


def fmt_ring(ring):
    return " ".join(f"{lon:.5f},{lat:.5f}" for lon, lat in ring)


def main(argv):
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    src, dst = Path(argv[1]), Path(argv[2])
    doc = json.loads(src.read_text(encoding="utf-8"))
    features = doc.get("features") or []
    out = ["FILEDEDUP-TZDATA 1"]
    zones = 0
    for feat in features:
        props = feat.get("properties") or {}
        tzid = props.get("tzid")
        geom = feat.get("geometry") or {}
        if not tzid or not geom:
            continue
        polys = []
        if geom.get("type") == "Polygon":
            polys = [geom.get("coordinates") or []]
        elif geom.get("type") == "MultiPolygon":
            polys = geom.get("coordinates") or []
        for poly in polys:
            if not poly:
                continue
            all_lats = [p[1] for ring in poly for p in ring]
            all_lons = [p[0] for ring in poly for p in ring]
            if not all_lats:
                continue
            out.append(
                f"ZONE\t{tzid}\t{min(all_lats):.5f} {min(all_lons):.5f} "
                f"{max(all_lats):.5f} {max(all_lons):.5f}"
            )
            for idx, ring in enumerate(poly):
                kind = "OUTER" if idx == 0 else "HOLE"
                out.append(f"RING\t{kind}\t{fmt_ring(ring)}")
            zones += 1
    dst.write_text("\n".join(out) + "\n", encoding="utf-8")
    print(f"wrote {dst}: {zones} polygons from {src}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
