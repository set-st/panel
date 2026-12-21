#!/usr/bin/env python3
"""Rasterise Ukraine's hromadas into maps for the 1024x600 panel.

Usage:  python3 tools/gen_map.py [alerts.json]

Outputs (committed, generated):
  config/panel/map_tables.h  oblast/raion/hromada tables + projection
  config/panel/map_small.h   252x168 country map, for the tile card
  config/panel/map_big.h     752x500 country map with hromada borders, for the
                             full-page view and the web editor

Encoding (same as Prospector's tools/genmap.py):
  3 bytes per run: value lo, value hi, count (1..255)
  value bits 0..11  hromada index + 1 (0 = outside Ukraine)
  bit 14            raion border pixel
  bit 15            oblast border / country outline pixel
  bit 13            hromada border pixel (big map only)
Runs never cross a row, so *_ROW[y] is the index of row y's first run: the
firmware can crop a window and hit-test a pixel without decoding everything.

Data: OCHA COD-AB Ukraine (HDX "cod-ab-ukr", CC BY-IGO), ukr_admin3.geojson.
"""
from __future__ import annotations

import io
import json
import math
import sys
import urllib.request
import zipfile
from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
CACHE = ROOT / "tools/data/cache"
SRC = CACHE / "ukr_admin3.geojson"
URL = ("https://data.humdata.org/dataset/d23f529f-31e4-4021-a65b-13987e5cfb42/resource/"
       "e65466f4-bdc6-4b11-b62f-23458aacf3c3/download/ukr_admin_boundaries.geojson.zip")

SMALL_H = 168          # tile map: 252x168 (3:2, same proportions as the country)
BIG_H = 500            # full-page map: 752x500
SS_BIG = 2             # supersampling for the big map

OBLAST_ISO = {
    "Вінницька": "UA-05", "Волинська": "UA-07", "Луганська": "UA-09",
    "Дніпропетровська": "UA-12", "Донецька": "UA-14", "Житомирська": "UA-18",
    "Закарпатська": "UA-21", "Запорізька": "UA-23", "Івано-Франківська": "UA-26",
    "Київ": "UA-30", "Київська": "UA-32", "Кіровоградська": "UA-35",
    "Севастополь": "UA-40", "Автономна Республіка Крим": "UA-43", "Львівська": "UA-46",
    "Миколаївська": "UA-48", "Одеська": "UA-51", "Полтавська": "UA-53",
    "Рівненська": "UA-56", "Сумська": "UA-59", "Тернопільська": "UA-61",
    "Харківська": "UA-63", "Херсонська": "UA-65", "Хмельницька": "UA-68",
    "Черкаська": "UA-71", "Чернігівська": "UA-74", "Чернівецька": "UA-77",
}
# Old raion names the alert feed may still use -> current name
RAION_ALIASES = {
    ("UA-63", "Красноградський"): "Берестинський",
    ("UA-12", "Новомосковський"): "Самарівський",
}


def norm(s: str) -> str:
    return s.replace("’", "").replace("'", "").replace("ʼ", "").strip()


def zone_key(rtype: str, name: str):
    """API zone -> ('R'|'H', normalized name). Same rules as the firmware."""
    n = norm(name)
    if rtype == "District":
        return "R", n.removesuffix(" район")
    if " та " in n:
        n = n.split(" та ", 1)[1]
    return "H", n.removesuffix(" територіальна громада")


def load():
    if not SRC.exists():
        CACHE.mkdir(parents=True, exist_ok=True)
        print("downloading COD-AB ...")
        data = urllib.request.urlopen(URL, timeout=600).read()
        with zipfile.ZipFile(io.BytesIO(data)) as z:
            SRC.write_bytes(z.read("ukr_admin3.geojson"))
    return json.loads(SRC.read_text())["features"]


def cstr(s: str) -> str:
    out = '"'
    for c in s:
        if ord(c) < 128 and c not in '"\\':
            out += c
        else:
            out += "".join(f"\\x{b:02x}" for b in c.encode()) + '""'
    return out + '"'


def array_lines(values, per_line: int, indent: str = "  ") -> list[str]:
    return [indent + ",".join(str(v) for v in values[i:i + per_line]) + ","
            for i in range(0, len(values), per_line)]


def main() -> int:
    feats = load()
    oblasts = sorted(set(OBLAST_ISO.values()))
    raions: list[tuple[int, str]] = []
    rindex: dict[tuple[int, str], int] = {}
    hrom: list[tuple[int, int, str]] = []
    for f in feats:
        p = f["properties"]
        o = oblasts.index(OBLAST_ISO[p["adm1_name1"]])
        rk = (o, norm(p["adm2_name1"]))
        if rk not in rindex:
            rindex[rk] = len(raions)
            raions.append(rk)
        hrom.append((o, rindex[rk], norm(p["adm3_name1"])))
    raion_rows = [(o, n, rindex[(o, n)]) for o, n in raions]
    for (iso, old), new in RAION_ALIASES.items():
        o = oblasts.index(iso)
        if (o, new) in rindex:
            raion_rows.append((o, old, rindex[(o, new)]))

    def polys(f):
        g = f["geometry"]
        return g["coordinates"] if g["type"] == "MultiPolygon" else [g["coordinates"]]

    lon0 = lat0 = 1e9
    lon1 = lat1 = -1e9
    for f in feats:
        for poly in polys(f):
            for x, y in poly[0]:
                lon0, lon1 = min(lon0, x), max(lon1, x)
                lat0, lat1 = min(lat0, y), max(lat1, y)
    k = math.cos(math.radians((lat0 + lat1) / 2))
    geo_w, geo_h = (lon1 - lon0) * k, lat1 - lat0

    def ob(v):
        return hrom[v - 1][0] if v else -1

    def rn(v):
        return hrom[v - 1][1] if v else -1

    def raster(h: int, ss: int, hromada_borders: bool):
        sc = (h - 1) / geo_h
        w = round(geo_w * sc) + 1

        def xy(p, s):
            return ((p[0] - lon0) * k * sc * s, (lat1 - p[1]) * sc * s)

        img = Image.new("I", (w * ss, h * ss), 0)
        d = ImageDraw.Draw(img)
        for i, f in enumerate(feats):
            for poly in polys(f):
                d.polygon([xy(p, ss) for p in poly[0]], fill=i + 1)
        if ss > 1:
            img = img.resize((w, h), Image.NEAREST)
        px = img.load()
        grid = [[px[x, y] for x in range(w)] for y in range(h)]

        # hromadas smaller than a pixel: give them their centroid pixel
        present = {v for row in grid for v in row}
        for i, f in enumerate(feats):
            if i + 1 in present:
                continue
            ring = max((poly[0] for poly in polys(f)), key=len)
            cx = sum(p[0] for p in ring) / len(ring)
            cy = sum(p[1] for p in ring) / len(ring)
            x, y = (int(v) for v in xy((cx, cy), 1))
            if 0 <= x < w and 0 <= y < h and grid[y][x]:
                grid[y][x] = i + 1

        vals = []
        for y in range(h):
            row = grid[y]
            below = grid[y + 1] if y + 1 < h else None
            above = grid[y - 1] if y else None
            for x in range(w):
                v = row[x]
                if not v:
                    vals.append(0)
                    continue
                flags = 0
                for n, fwd in ((row[x + 1] if x + 1 < w else 0, True), (row[x - 1] if x else 0, False),
                               (below[x] if below else 0, True), (above[x] if above else 0, False)):
                    if n == 0 or (fwd and ob(n) != ob(v)):
                        flags |= 0x8000
                    elif fwd and rn(n) != rn(v):
                        flags |= 0x4000
                    elif fwd and hromada_borders and n != v:
                        flags |= 0x2000
                vals.append(v | flags)
        return w, h, vals

    def encode(vals, w: int, h: int):
        rle, rows = bytearray(), []
        for y in range(h):
            rows.append(len(rle) // 3)
            seg = vals[y * w:(y + 1) * w]
            i = 0
            while i < len(seg):
                j = i
                while j < len(seg) and seg[j] == seg[i] and j - i < 255:
                    j += 1
                rle += bytes((seg[i] & 0xFF, seg[i] >> 8, j - i))
                i = j
        return rle, rows

    print("rasterising ...")
    sw, sh, svals = raster(SMALL_H, 4, False)
    srle, srows = encode(svals, sw, sh)
    bw, bh, bvals = raster(BIG_H, SS_BIG, True)
    brle, brows = encode(bvals, bw, bh)
    print(f"small {sw}x{sh}: RLE {len(srle)} B + rows {4 * len(srows)} B")
    print(f"big   {bw}x{bh}: RLE {len(brle)} B + rows {4 * len(brows)} B")

    # ---- headers ----
    T = ["// Generated by tools/gen_map.py - do not edit.",
         "// Boundaries: OCHA COD-AB Ukraine (data.humdata.org/dataset/cod-ab-ukr), CC BY-IGO",
         "#pragma once",
         "#include <cstdint>",
         "",
         f"#define MAP_OBLASTS {len(oblasts)}",
         f"#define MAP_RAION_ROWS {len(raion_rows)}",
         f"#define MAP_HROMADAS {len(hrom)}",
         "// pixel (x, y) centre -> lon = MAP_LON0 + (x + 0.5) / MAP_PX_LON, lat = MAP_LAT1 - (y + 0.5) / MAP_PX_LAT",
         "// (the projection is shared: both rasters use the same origin and scale per pixel of themselves)",
         f"#define MAP_LON0 {lon0:.6f}f",
         f"#define MAP_LAT1 {lat1:.6f}f",
         "struct MapRaion { uint8_t oblast; uint8_t raion; const char *name; };",
         "struct MapHromada { uint8_t oblast; uint8_t raion; const char *name; };",
         "static const char *const MAP_OBLAST_CODES[MAP_OBLASTS] = {"
         + ", ".join(f'"{c}"' for c in oblasts) + "};",
         "static const MapRaion MAP_RAION[MAP_RAION_ROWS] = {"]
    T += [f"  {{{o},{r},{cstr(n)}}}," for o, n, r in raion_rows]
    T.append("};")
    T.append("static const MapHromada MAP_HROMADA[MAP_HROMADAS] = {")
    T += [f"  {{{o},{r},{cstr(n)}}}," for o, r, n in hrom]
    T.append("};")
    (ROOT / "config/panel/map_tables.h").write_text("\n".join(T) + "\n")

    def raster_header(name: str, w: int, h: int, rle: bytearray, rows: list[int],
                      px_lon: float, px_lat: float, comment: str) -> str:
        L = ["// Generated by tools/gen_map.py - do not edit.",
             f"// {comment}",
             "#pragma once",
             "#include <cstdint>",
             "",
             f"#define {name}_W {w}",
             f"#define {name}_H {h}",
             f"#define {name}_RLE_LEN {len(rle)}",
             f"// pixels per degree at this raster's scale (for lat/lon of a pixel)",
             f"#define {name}_PX_LON {px_lon:.6f}f",
             f"#define {name}_PX_LAT {px_lat:.6f}f",
             f"// {name}_ROW[y] = index of row y's first (lo, hi, count) triple",
             f"static const uint32_t {name}_ROW[{h}] = {{"]
        L += array_lines(rows, 16)
        L.append("};")
        L.append(f"static const uint8_t {name}_RLE[{name}_RLE_LEN] = {{")
        L += array_lines(list(rle), 36)
        L.append("};")
        return "\n".join(L) + "\n"

    (ROOT / "config/panel/map_small.h").write_text(raster_header(
        "MAP_S", sw, sh, srle, srows, k * (sh - 1) / geo_h, (sh - 1) / geo_h,
        f"Country map for the tile card: {sw}x{sh}, oblast and raion borders."))
    (ROOT / "config/panel/map_big.h").write_text(raster_header(
        "MAP_B", bw, bh, brle, brows, k * (bh - 1) / geo_h, (bh - 1) / geo_h,
        f"Country map for the full-page view and the web editor: {bw}x{bh}, "
        "oblast, raion and hromada borders."))

    # ---- preview ----
    level = [0] * len(hrom)
    if len(sys.argv) > 1:
        api = json.loads(Path(sys.argv[1]).read_text())
        for iso, reg in api.get("regions", {}).items():
            if iso not in oblasts:
                continue
            o = oblasts.index(iso)
            lv = {"red": 2, "yellow": 1}.get(reg.get("alert_level"), 0)
            parts = reg.get("partial") or []
            if reg.get("alert") or (lv and not parts):
                for hi, hh in enumerate(hrom):
                    if hh[0] == o:
                        level[hi] = max(level[hi], lv or 2)
            for p in parts:
                plv = {"red": 2, "yellow": 1}.get(p.get("alert_level"), 0)
                t, n = zone_key(p["region_type"], p["name"])
                if t == "R":
                    rids = {r for ro, rname, r in raion_rows if ro == o and rname == n}
                    for hi, hh in enumerate(hrom):
                        if hh[1] in rids:
                            level[hi] = max(level[hi], plv)
                else:
                    for hi, hh in enumerate(hrom):
                        if hh[0] == o and hh[2] == n:
                            level[hi] = max(level[hi], plv)
        print("preview: levels from", sys.argv[1])
    else:
        # no API response: a deterministic demo pattern to judge the rendering
        demo_red = {"UA-63", "UA-59", "UA-14", "UA-65"}
        demo_yellow = {"UA-12", "UA-23", "UA-74"}
        for hi, hh in enumerate(hrom):
            code = oblasts[hh[0]]
            if code in demo_red:
                level[hi] = 2
            elif code in demo_yellow:
                level[hi] = 1
        for hi in range(0, len(hrom), 37):
            level[hi] = max(level[hi], 1)
        print("preview: demo pattern (no alerts.json given)")

    col = {0: (0, 150, 0), 1: (255, 200, 0), 2: (230, 0, 0)}
    nodata = {oblasts.index("UA-40"), oblasts.index("UA-43")}

    def render(w, h, vals, scale, out: Path, hromada_borders: bool):
        img = Image.new("RGB", (w, h), (11, 17, 20))
        px = img.load()
        for y in range(h):
            for x in range(w):
                v = vals[y * w + x]
                if not v:
                    continue
                hi = (v & 0xFFF) - 1
                c = (75, 75, 75) if hrom[hi][0] in nodata else col[level[hi]]
                if v & 0x8000:
                    c = (25, 25, 25)
                elif v & 0x4000:
                    c = tuple(int(a * 0.7) for a in c)
                elif hromada_borders and v & 0x2000:
                    c = tuple(int(a * 0.82) for a in c)
                px[x, y] = c
        if scale > 1:
            img = img.resize((w * scale, h * scale), Image.NEAREST)
        img.save(out)
        print(f"{out.relative_to(ROOT)}: {img.size[0]}x{img.size[1]}")

    render(sw, sh, svals, 2, ROOT / "tools/preview_map_small.png", False)
    render(bw, bh, bvals, 1, ROOT / "tools/preview_map_big.png", True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
