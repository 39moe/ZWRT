#!/usr/bin/env python3
"""Extract the optional ZOAF v3 icon pack from an oaf.db / v3.db.

The file passed here is the SQM/OAF *rule* database (ZOAF v2/v3).  This tool
does NOT apply or copy any SQM rules: it only extracts the optional embedded
`sprite.webp` + `apps.json` icon pack (ZOAF v3 ICON_META_KIND=5 /
ICON_CHUNK_KIND=4 records) so the audit UI can show application icons.

Usage:
    python3 extract-oaf-icons.py /path/to/v3.db --out /tmp/run/sqm-npu-icons
    # or for the audit-only endpoint:
    python3 extract-oaf-icons.py v3.db --out /tmp/run/zte-audit-icons

Then (if luci-app-zte-sqm is not managing the normal endpoint):
    ln -sfn /tmp/run/sqm-npu-icons /www/luci-static/resources/zte-audit-icons

Exit status 0 when an icon pack was extracted, 1 when the db has none.
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import sys
import zlib

OAF_MAGIC = b"ZOAF"
ICON_META_KIND = 5
ICON_CHUNK_KIND = 4
ICON_META_SIZE = 20
MAX_ICON_FILE_BYTES = 262144
ICON_CHUNK_BYTES = 60000


def extract(payload: bytes) -> dict[str, bytes]:
    # Locate a plausible ICON_META record: [5][ver=1][u16 res][u32 sprite_len]
    # [u32 apps_len][u32 sprite_crc][u32 apps_crc].  Records are TLV-ish but
    # other record kinds can contain arbitrary bytes, so validate CRC after
    # reassembling chunks before accepting the result.
    metas: list[tuple[int, int, int, int]] = []
    for off in range(len(payload) - ICON_META_SIZE):
        if payload[off] != ICON_META_KIND:
            continue
        ver, res, slen, alen, scrc, acrc = struct.unpack_from("<BHIIII", payload, off + 1)
        if ver != 1 or res != 0:
            continue
        if not (1 <= slen <= MAX_ICON_FILE_BYTES and 1 <= alen <= MAX_ICON_FILE_BYTES):
            continue
        metas.append((slen, alen, scrc, acrc))
    if not metas:
        raise ValueError("no ZOAF v3 ICON_META record found (db has no icon pack)")
    slen, alen, scrc, acrc = metas[0]

    # Gather ICON_CHUNK records anywhere in the payload.  A valid record is:
    # [4][file_id u8][seq u16][chunk_len u16][data chunk_len].  Keep the first
    # candidate per (file_id, seq); the final CRC/length check filters garbage.
    parts: dict[int, dict[int, bytes]] = {0: {}, 1: {}}
    for off in range(len(payload) - 6):
        if payload[off] != ICON_CHUNK_KIND:
            continue
        fid, seq, clen = struct.unpack_from("<BHH", payload, off + 1)
        if fid not in (0, 1) or clen == 0 or clen > ICON_CHUNK_BYTES:
            continue
        end = off + 6 + clen
        if end > len(payload):
            continue
        # A chunk record must be followed by another valid record kind or the
        # end of payload; accept even without that (CRC validates later).
        parts[fid].setdefault(seq, payload[off + 6:end])

    def assemble(fid: int, length: int, crc: int) -> bytes | None:
        out = bytearray()
        for seq in sorted(parts[fid]):
            if seq != len(out) // ICON_CHUNK_BYTES:
                continue
            out.extend(parts[fid][seq])
        if len(out) != length:
            return None
        if (zlib.crc32(out) & 0xFFFFFFFF) != crc:
            return None
        return bytes(out)

    sprite = assemble(0, slen, scrc)
    apps = assemble(1, alen, acrc)
    if sprite is None or apps is None:
        raise ValueError("icon records found but sprite/apps CRC/length validation failed")
    # validate apps.json shape (same checks as compile-oaf-db.py)
    meta = json.loads(apps.decode("utf-8"))
    if not isinstance(meta, dict) or not isinstance(meta.get("apps"), dict):
        raise ValueError("apps.json has no 'apps' object")
    return {"sprite.webp": sprite, "apps.json": apps}


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract ZOAF v3 icon pack from an oaf.db")
    ap.add_argument("db", help="oaf.db / v3.db path")
    ap.add_argument("--out", required=True, help="output directory")
    args = ap.parse_args()

    data = open(args.db, "rb").read()
    if len(data) < 28 or data[:4] != OAF_MAGIC:
        print("not a ZOAF database", file=sys.stderr)
        return 2
    magic, version, flags, reserved, count, plen, crc = struct.unpack_from("<4sHHQIII", data, 0)
    if version < 3:
        print(f"ZOAF v{version}: no icon pack section (need v3)", file=sys.stderr)
        return 1
    payload = data[28:28 + plen]
    if len(payload) != plen:
        print("truncated ZOAF payload", file=sys.stderr)
        return 2
    if (zlib.crc32(payload) & 0xFFFFFFFF) != crc:
        print("ZOAF payload CRC mismatch", file=sys.stderr)
        return 2
    try:
        files = extract(payload)
    except ValueError as e:
        print(str(e), file=sys.stderr)
        return 1

    os.makedirs(args.out, exist_ok=True)
    for name, blob in files.items():
        with open(os.path.join(args.out, name), "wb") as f:
            f.write(blob)
    print(f"extracted icon pack to {args.out}: "
          f"sprite.webp={len(files['sprite.webp'])}B apps.json={len(files['apps.json'])}B")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
