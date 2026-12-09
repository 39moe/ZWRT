#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate the 16x16 app-icon sprite used by luci-app-zte-sqm.

Input  : a compiled ZOAF v2/v3 ``oaf.db`` (app catalog) and optionally the OAF
         text rules (``custom_oaf.cfg``) to find one domain per app.
Output : ``sprite.webp``  (tile grid, default 24 columns x 16px)
         ``apps.json``    (``app_id -> [col, row]``, plus tile/cols/rows)
         ``apps-names.json`` (``app_id -> label``)

Icon resolution per app (first hit wins):
  1. https://<domain>/favicon.ico          2. https://<domain>/apple-touch-icon.png
  3. http://<domain>/favicon.ico           4. <link rel="icon"> of the homepage
  5. https://api.iowen.cn/favicon/<domain>.png
  6. https://www.google.com/s2/favicons?sz=64&domain=<domain>
Apps without a domain, or whose icon cannot be fetched, get a coloured letter
tile (first label char) baked into the same sprite.  Known "default globe"
images returned by the fallback services are discarded so they never mask a
real brand icon.

Examples
--------
  ./gen-app-icons.py --db /etc/sqm-npu/oaf.db \
                     --cfg /etc/sqm-npu/custom_oaf.cfg --out ./icons

  # behind a proxy / SOCKS (curl is used for the SOCKS leg)
  ./gen-app-icons.py --db oaf.db --cfg cfg --out icons \
                     --proxy http://127.0.0.1:7897 --socks socks5h://127.0.0.1:7897

Requires Pillow (``pip install pillow``) and, for favicon fetching, network
access to the domains above.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import re
import socket
import subprocess
import sys
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed

from PIL import Image, ImageChops, ImageDraw, ImageFont, ImageStat

HTML_ICON_RE = re.compile(
    r'<link[^>]+rel=["\']?[^"\'>]*icon[^"\'>]*["\']?[^>]*href=["\']([^"\']+)["\']',
    re.I)
RULE_RE = re.compile(r"^(?:(\d+)\s+)?([^:\[\]]+?):\s*(\[.+\])(?:\s+(@?\S+))?$")

FONTS = [
    r"C:\Windows\Fonts\msyh.ttc",
    r"C:\Windows\Fonts\msyhbd.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
    "/System/Library/Fonts/PingFang.ttc",
]
COLOURS = [
    (0xEF, 0x44, 0x44), (0xF9, 0x73, 0x16), (0xEA, 0xB3, 0x08),
    (0x10, 0xB9, 0x81), (0x06, 0xB6, 0xD4), (0x3B, 0x82, 0xF6),
    (0x63, 0x66, 0xF1), (0x94, 0xA3, 0xB8), (0xEC, 0x48, 0x99),
    (0x8B, 0x5C, 0xF6),
]


class Fetch:
    def __init__(self, proxy: str, socks: str, timeout: int):
        self.socks = socks
        self.timeout = timeout
        handler = urllib.request.ProxyHandler(
            {"http": proxy, "https": proxy} if proxy else {})
        self.opener = urllib.request.build_opener(handler)

    def get(self, url: str) -> bytes | None:
        if self.socks:
            try:
                out = subprocess.run(
                    ["curl", "-x", self.socks, "-sL", "--max-time",
                     str(self.timeout), url],
                    capture_output=True, timeout=self.timeout + 2).stdout
                if len(out) >= 64:
                    return out
            except Exception:
                pass
        try:
            req = urllib.request.Request(url, headers={
                "User-Agent": "Mozilla/5.0 (compatible; zte-sqm-iconpack/1.0)",
                "Accept": "image/*,*/*",
            })
            with self.opener.open(req, timeout=self.timeout) as r:
                return r.read(262144)
        except Exception:
            return None

    def image(self, url: str) -> Image.Image | None:
        raw = self.get(url)
        if not raw or len(raw) < 64:
            return None
        try:
            im = Image.open(io.BytesIO(raw))
            im.load()
            return im.convert("RGBA")
        except Exception:
            return None


def parse_db(path: str) -> dict[int, str]:
    data = open(path, "rb").read()
    if data[:4] != b"ZOAF":
        raise SystemExit("not a ZOAF database: %s" % path)
    ver = int.from_bytes(data[4:6], "little")
    if ver not in (1, 2, 3):
        raise SystemExit("unsupported ZOAF version %d: %s" % (ver, path))
    rec_cnt = int.from_bytes(data[16:20], "little")
    plen = int.from_bytes(data[20:24], "little")
    payload = data[28:28 + plen]
    apps: dict[int, str] = {}
    off = n = 0
    while off < len(payload) and n < rec_cnt:
        kind = payload[off]
        if kind == 3:
            aid = int.from_bytes(payload[off + 2:off + 4], "little")
            ll = payload[off + 4]
            apps[aid] = payload[off + 5:off + 5 + ll].decode("utf-8", "replace")
            off += 5 + ll
        elif kind == 1:
            off += 6 + payload[off + 5]
        elif kind == 2:
            nl, dl, rl, hl = payload[off + 14:off + 18]
            off += 18 + nl + dl + rl + hl
        elif kind == 4:
            # ZOAF v3 icon chunk: [4][fid][u16 seq][u16 len][data]
            off += 6 + int.from_bytes(payload[off + 4:off + 6], "little")
        elif kind == 5:
            # ZOAF v3 icon meta record (fixed 20 bytes)
            off += 20
        else:
            raise SystemExit("corrupt oaf.db: kind %d at %d" % (kind, off))
        n += 1
    return apps


def parse_domains(path: str) -> dict[int, list[str]]:
    doms: dict[int, list[str]] = {}
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        m = RULE_RE.match(line)
        if not m or not m.group(1):
            continue
        aid = int(m.group(1))
        if len(doms.get(aid, [])) >= 3:
            continue
        for sub in re.findall(r"\[([^\]]*)\]", m.group(3)):
            f = sub.split(";")
            if len(f) < 4:
                continue
            for h in f[3].split(","):
                h = h.strip().strip(".").lower()
                if not h or "*" in h or "." not in h:
                    continue
                if not re.fullmatch(r"[a-z0-9.-]+", h) or h.split(".")[-1].isdigit():
                    continue
                if h not in doms.setdefault(aid, []):
                    doms[aid].append(h)
        if len(doms.get(aid, [])) >= 3:
            continue
    return doms


def fetch_icon(fx: Fetch, hosts: list[str]) -> Image.Image | None:
    for host in hosts:
        for scheme in ("https", "http"):
            for path in ("/favicon.ico", "/apple-touch-icon.png"):
                im = fx.image("%s://%s%s" % (scheme, host, path))
                if im is not None:
                    return im
        html = fx.get("https://%s/" % host) or fx.get("http://%s/" % host)
        if html:
            m = HTML_ICON_RE.search(html[:200000].decode("utf-8", "replace"))
            if m:
                href = m.group(1).strip()
                if href.startswith("//"):
                    href = "https:" + href
                elif href.startswith("/"):
                    href = "https://%s%s" % (host, href)
                elif not href.startswith("http"):
                    href = "https://%s/%s" % (host, href)
                im = fx.image(href)
                if im is not None:
                    return im
        im = fx.image("https://api.iowen.cn/favicon/%s.png" % host)
        if im is not None:
            return im
        im = fx.image("https://www.google.com/s2/favicons?sz=64&domain=" +
                      urllib.parse.quote(host))
        if im is not None:
            return im
    return None


def diff(im: Image.Image, ref: Image.Image) -> float:
    a = im.convert("RGBA").resize((16, 16), Image.LANCZOS)
    return sum(ImageStat.Stat(ImageChops.difference(a, ref)).mean) / 4.0


def letter_tile(ch: str, seed: int, tile: int) -> Image.Image:
    bg = COLOURS[seed % len(COLOURS)]
    size = tile * 4
    big = Image.new("RGBA", (size, size), bg + (255,))
    d = ImageDraw.Draw(big)
    font = None
    for fp in FONTS:
        try:
            font = ImageFont.truetype(fp, int(tile * 3.0))
            break
        except Exception:
            continue
    if font is None:
        font = ImageFont.load_default()
    txt = ch or "?"
    box = d.textbbox((0, 0), txt, font=font)
    w, h = box[2] - box[0], box[3] - box[1]
    d.text(((size - w) / 2 - box[0], (size - h) / 2 - box[1]), txt,
           font=font, fill=(255, 255, 255, 255))
    return big.resize((tile, tile), Image.LANCZOS)


def main() -> int:
    ap = argparse.ArgumentParser(description="build the zte-sqm app icon sprite")
    ap.add_argument("--db", required=True, help="compiled oaf.db (ZOAF v2/v3)")
    ap.add_argument("--cfg", help="OAF text rules (custom_oaf.cfg) for domains")
    ap.add_argument("--out", required=True, help="output directory")
    ap.add_argument("--proxy", default=os.environ.get("ICON_PROXY", ""),
                    help="HTTP(S) proxy for favicon fetching")
    ap.add_argument("--socks", default=os.environ.get("ICON_SOCKS", ""),
                    help="SOCKS proxy used via curl (e.g. socks5h://127.0.0.1:7897)")
    ap.add_argument("--tile", type=int, default=16, help="tile size in px (16)")
    ap.add_argument("--cols", type=int, default=24, help="sprite columns (24)")
    ap.add_argument("--quality", type=int, default=90, help="WebP quality (90)")
    ap.add_argument("--workers", type=int, default=24)
    ap.add_argument("--timeout", type=int, default=4)
    ap.add_argument("--offline", action="store_true",
                    help="reuse cached icons only, do not fetch")
    args = ap.parse_args()

    apps = parse_db(args.db)
    doms = parse_domains(args.cfg) if args.cfg else {}
    ids = sorted(apps)
    os.makedirs(args.out, exist_ok=True)
    cache = os.path.join(args.out, "raw")
    os.makedirs(cache, exist_ok=True)
    socket.setdefaulttimeout(args.timeout)
    fx = Fetch(args.proxy, args.socks, args.timeout)

    defaults: list[Image.Image] = []
    if not args.offline:
        for url in ("https://www.google.com/s2/favicons?sz=64&domain=nonexistent-icon-probe.invalid",
                    "https://api.iowen.cn/favicon/nonexistent-icon-probe.invalid.png"):
            im = fx.image(url)
            if im is not None:
                defaults.append(im.resize((16, 16), Image.LANCZOS))

    icons: dict[int, Image.Image] = {}
    for aid in ids:
        fp = os.path.join(cache, "%d.png" % aid)
        if os.path.exists(fp) and os.path.getsize(fp) > 64:
            try:
                im = Image.open(fp)
                im.load()
                icons[aid] = im.convert("RGBA")
            except Exception:
                pass

    todo = [(a, doms[a][:3]) for a in ids if a in doms and a not in icons]
    if not args.offline:
        with ThreadPoolExecutor(max_workers=args.workers) as ex:
            futs = {ex.submit(fetch_icon, fx, hs): a for a, hs in todo}
            done = 0
            for fut in as_completed(futs):
                aid = futs[fut]
                done += 1
                try:
                    im = fut.result()
                except Exception:
                    im = None
                if im is None or any(diff(im, ref) < 4.0 for ref in defaults):
                    continue
                try:
                    im.save(os.path.join(cache, "%d.png" % aid))
                except Exception:
                    pass
                icons[aid] = im
                if done % 50 == 0:
                    print("fetched %d/%d (ok=%d)" % (done, len(todo), len(icons)),
                          flush=True)

    rows = (len(ids) + args.cols - 1) // args.cols
    sprite = Image.new("RGBA", (args.cols * args.tile, rows * args.tile), (0, 0, 0, 0))
    index = {}
    for i, aid in enumerate(ids):
        x, y = (i % args.cols) * args.tile, (i // args.cols) * args.tile
        im = icons.get(aid)
        if im is None:
            im = letter_tile(apps[aid][:1], aid, args.tile)
        sprite.paste(im.resize((args.tile, args.tile), Image.LANCZOS), (x, y))
        index[aid] = [x // args.tile, y // args.tile]

    sprite_path = os.path.join(args.out, "sprite.webp")
    sprite.save(sprite_path, "WEBP", quality=args.quality, method=6)
    json.dump({"tile": args.tile, "cols": args.cols, "rows": rows, "apps": index},
              open(os.path.join(args.out, "apps.json"), "w", encoding="utf-8"),
              ensure_ascii=False, separators=(",", ":"))
    json.dump({str(a): apps[a] for a in ids},
              open(os.path.join(args.out, "apps-names.json"), "w", encoding="utf-8"),
              ensure_ascii=False, separators=(",", ":"))
    print("apps=%d icons=%d placeholders=%d sprite=%d bytes grid=%dx%d" % (
        len(ids), len(icons), len(ids) - len(icons),
        os.path.getsize(sprite_path), args.cols, rows))
    return 0


if __name__ == "__main__":
    sys.exit(main())
