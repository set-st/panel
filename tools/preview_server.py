#!/usr/bin/env python3
"""Serve the panel editor with a fake device API, for looking at it offline.

    python3 tools/preview_server.py [--port 8877] [--levels demo|none]

Serves the repository root (so tools/configurator_preview.html loads
config/panel/configurator.js and .css) and the two map endpoints the editor
uses:

  GET /api/map.bin  the raster + hromada table, assembled from the generated
                    config/panel/map_big.h and map_tables.h, exactly as
                    config/panel/map_web.h streams it
  GET /api/alerts   levels for a demo alert picture

Open http://127.0.0.1:8877/tools/configurator_preview.html#map in a browser.
The device entities themselves are emulated in the page (localStorage), so
nothing is written anywhere.
"""
from __future__ import annotations

import argparse
import json
import re
import struct
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TABLES = ROOT / "config/panel/map_tables.h"
BIG = ROOT / "config/panel/map_big.h"

# Demo alert picture: whole oblasts, so the map looks alive.
DEMO_RED = ["UA-63", "UA-59", "UA-14", "UA-65"]
DEMO_YELLOW = ["UA-12", "UA-23", "UA-74"]


def decode_cstring(line: str) -> str:
    """Decode the escaped UTF-8 literals tools/gen_map.py writes."""
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', line)
    raw = "".join(parts)
    return bytes(raw, "ascii").decode("unicode_escape").encode("latin-1").decode("utf-8")


def parse_arrays(path: Path) -> dict[str, list[int]]:
    """Collect the integer arrays of a generated raster header."""
    text = path.read_text()
    out: dict[str, list[int]] = {}
    for name in ("MAP_B_ROW", "MAP_B_RLE"):
        m = re.search(rf"static const [a-z0-9_]+ {name}\[[^\]]*\] = \{{(.*?)\n\}};", text, re.S)
        if not m:
            raise SystemExit(f"{path}: {name} not found")
        out[name] = [int(v) for v in re.findall(r"\d+", m.group(1))]
    return out


def parse_tables() -> tuple[list[str], list[tuple[int, int, str]]]:
    text = TABLES.read_text()
    m = re.search(r"MAP_OBLAST_CODES\[[^\]]*\] = \{(.*?)\};", text, re.S)
    if not m:
        raise SystemExit("MAP_OBLAST_CODES not found")
    codes = re.findall(r'"(UA-\d\d)"', m.group(1))
    hrom = []
    block = re.search(r"MAP_HROMADA\[[^\]]*\] = \{(.*?)\n\};", text, re.S)
    if not block:
        raise SystemExit("MAP_HROMADA not found")
    for line in block.group(1).splitlines():
        row = re.match(r"\s*\{(\d+),(\d+),(.*)\},?\s*$", line)
        if row:
            hrom.append((int(row.group(1)), int(row.group(2)), decode_cstring(row.group(3))))
    return codes, hrom


def build_map_bin(codes: list[str], hrom: list[tuple[int, int, str]]) -> bytes:
    arrays = parse_arrays(BIG)
    rows = arrays["MAP_B_ROW"]
    rle = arrays["MAP_B_RLE"]
    defines = dict(re.findall(r"#define (MAP_B_[WH]|MAP_RAION_ROWS) (\d+)", BIG.read_text() + TABLES.read_text()))
    w, h = int(defines["MAP_B_W"]), int(defines["MAP_B_H"])
    raions = int(defines["MAP_RAION_ROWS"])
    head = bytearray(b"PMAP")
    head += struct.pack("<HHHIHHH", 1, w, h, len(rle), len(codes), raions, len(hrom))
    body = bytearray(head)
    body += b"".join(struct.pack("<I", r) for r in rows)
    for code in codes:
        body += code.encode() + b"\0"
    for oblast, raion, name in hrom:
        body += bytes((oblast, raion)) + name.encode() + b"\0"
    body += bytes(rle)
    return bytes(body)


def build_levels(codes: list[str], hrom: list[tuple[int, int, str]], mode: str) -> str:
    digits = ["0"] * len(hrom)
    if mode == "demo":
        red = {codes.index(c) for c in DEMO_RED if c in codes}
        yellow = {codes.index(c) for c in DEMO_YELLOW if c in codes}
        for i, (oblast, _, _) in enumerate(hrom):
            if oblast in red:
                digits[i] = "2"
            elif oblast in yellow:
                digits[i] = "1"
    return "".join(digits)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8877)
    ap.add_argument("--levels", default="demo", choices=["demo", "none"])
    args = ap.parse_args()

    codes, hrom = parse_tables()
    map_bin = build_map_bin(codes, hrom)
    levels = build_levels(codes, hrom, args.levels)
    alerts = json.dumps({
        "valid": True,
        "http": 200,
        "age": 120,
        "home": 885,
        "lat": 50.273,
        "lon": 30.47,
        "unmatched": 0,
        "levels": levels,
    }).encode()

    class Handler(SimpleHTTPRequestHandler):
        def __init__(self, *a, **kw):
            super().__init__(*a, directory=str(ROOT), **kw)

        def do_GET(self) -> None:  # noqa: N802
            if self.path.split("?")[0] == "/api/map.bin":
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(map_bin)))
                self.end_headers()
                self.wfile.write(map_bin)
                return
            if self.path.split("?")[0] == "/api/alerts":
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(alerts)))
                self.end_headers()
                self.wfile.write(alerts)
                return
            if self.path.split("?")[0] == "/favicon.ico":
                self.send_response(204)
                self.end_headers()
                return
            if self.path.split("?")[0] == "/api/airmon/webhook/status":
                body = json.dumps({
                    "webhook": {
                        "enabled": True, "registered": False, "callback": "http://192.168.1.178/api/airmon/webhook",
                        "last_http": 0, "last_attempt_age": -1, "last_ok_age": -1, "last_event_age": -1,
                        "events": 0, "secret_present": False, "last_error": "demo",
                    },
                    "noip": {
                        "enabled": False, "host": "", "user_set": False, "pass_set": False, "interval": 5,
                        "ok": False, "tried": False, "last_http": 0, "last_attempt_age": -1,
                        "last_ok_age": -1, "last_ip": "", "last_error": "", "events": 0,
                    },
                }).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            super().do_GET()

        def do_POST(self) -> None:  # noqa: N802
            if self.path.split("?")[0] in ("/api/map/refresh", "/api/airmon/webhook/refresh"):
                body = b'{"ok":true}'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_error(405, 'only /api/map/refresh and /api/airmon/webhook/refresh accept POST')

        def log_message(self, fmt: str, *a) -> None:
            print(f"{self.address_string()} {fmt % a}")

    print(f"map.bin: {len(map_bin)} bytes, {len(hrom)} hromadas; serve {ROOT} on :{args.port}")
    print(f"open http://127.0.0.1:{args.port}/tools/configurator_preview.html#map")
    ThreadingHTTPServer(("127.0.0.1", args.port), Handler).serve_forever()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
