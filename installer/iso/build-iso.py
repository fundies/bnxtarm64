#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 Greg Williamson
#
# Builds an ISO-9660 + Joliet driver disk image padded to >= 4 MiB so BMC
# VirtualMedia (OpenBMC / Supermicro / iLO / iDRAC) always accepts and mounts it.

import argparse
import os
import re
import sys
import pycdlib


def iso9660_name(name: str, is_dir: bool) -> str:
    upper = name.upper()
    if is_dir:
        clean = re.sub(r"[^A-Z0-9_]", "_", upper)[:31]
        return clean or "DIR"
    stem, ext = os.path.splitext(upper)
    stem = re.sub(r"[^A-Z0-9_]", "_", stem)[:24] or "FILE"
    ext = re.sub(r"[^A-Z0-9_]", "_", ext.lstrip("."))[:3]
    return f"{stem}.{ext};1" if ext else f"{stem}.;1"


def add_tree(iso: pycdlib.PyCdlib, src_root: str) -> None:
    seen_iso_dirs = {"/"}
    for cur_dir, dirs, files in os.walk(src_root):
        dirs.sort()
        files.sort()
        rel_dir = os.path.relpath(cur_dir, src_root)
        if rel_dir == ".":
            iso_dir = "/"
            joliet_dir = "/"
        else:
            parts = rel_dir.replace("\\", "/").split("/")
            iso_parts = [iso9660_name(p, True) for p in parts]
            iso_dir = "/" + "/".join(iso_parts)
            joliet_dir = "/" + "/".join(parts)
            if iso_dir not in seen_iso_dirs:
                iso.add_directory(iso_path=iso_dir, joliet_path=joliet_dir)
                seen_iso_dirs.add(iso_dir)

        used_names = set()
        for fname in files:
            src_path = os.path.join(cur_dir, fname)
            base_iso = iso9660_name(fname, False)
            cand = base_iso
            idx = 1
            while cand in used_names:
                stem, rest = base_iso.split(".", 1)
                cand = f"{stem[:20]}_{idx}.{rest}"
                idx += 1
            used_names.add(cand)
            iso_file = ("" if iso_dir == "/" else iso_dir) + "/" + cand
            joliet_file = ("" if joliet_dir == "/" else joliet_dir) + "/" + fname
            iso.add_file(src_path, iso_path=iso_file, joliet_path=joliet_file)


def main() -> int:
    ap = argparse.ArgumentParser(description="Build VirtualMedia-compatible ARM64 driver ISO")
    ap.add_argument("--stage", required=True, help="Staging directory to package into the ISO")
    ap.add_argument("--output", required=True, help="Output .iso file path")
    ap.add_argument("--volid", default="BNXTARM64", help="ISO-9660 volume label (<= 32 chars)")
    ap.add_argument("--min-mb", type=int, default=4, help="Minimum padded ISO size in MiB (default 4)")
    args = ap.parse_args()

    if not os.path.isdir(args.stage):
        print(f"ERROR: staging directory not found: {args.stage}", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)

    iso = pycdlib.PyCdlib()
    iso.new(
        interchange_level=3,
        joliet=3,
        vol_ident=args.volid[:32],
    )
    add_tree(iso, args.stage)
    iso.write(args.output)
    iso.close()

    min_bytes = args.min_mb * 1024 * 1024
    cur_size = os.path.getsize(args.output)
    if cur_size < min_bytes:
        with open(args.output, "ab") as f:
            f.write(b"\x00" * (min_bytes - cur_size))

    final_size = os.path.getsize(args.output)
    print(f"Built ISO: {args.output} ({final_size:,} bytes, Joliet+ISO9660, padded >= {args.min_mb} MiB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
