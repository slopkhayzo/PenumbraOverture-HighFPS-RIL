"""Compare the frame captures of two session runs (frame_capture, captures/).

Usage:
  python tools/compare_captures.py <run A> <run B> [--diff-dir <dir>]

Per capture tick: whether the frame hashes match, and for ticks both runs
saved as BMP, the pixels differing by more than 16 and 48 levels (largest
channel), the mean absolute difference and the PSNR. Two plain runs of the same
recording give the noise floor (film grain, flicker and other time-driven
effects); a change is real only where it clearly exceeds that floor.
--diff-dir writes amplified difference images.
"""

import argparse
import csv
import math
import os
import sys

import numpy as np


def captures(run):
    path = os.path.join(run, "captures", "captures.csv")
    if not os.path.exists(path):
        raise SystemExit(f"{run}: no captures/captures.csv")
    rows = {}
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            rows[int(r["tick"])] = r
    return rows


def load_bmp(path):
    data = open(path, "rb").read()
    offset = int.from_bytes(data[10:14], "little")
    width = int.from_bytes(data[18:22], "little", signed=True)
    height = int.from_bytes(data[22:26], "little", signed=True)
    pixels = np.frombuffer(data, dtype=np.uint8, offset=offset, count=width * abs(height) * 4)
    return pixels.reshape(abs(height), width, 4)[:, :, :3].astype(np.int16)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--diff-dir")
    args = ap.parse_args()
    ca, cb = captures(args.a), captures(args.b)
    empty_a = sum(1 for r in ca.values() if r.get("empty") == "1")
    empty_b = sum(1 for r in cb.values() if r.get("empty") == "1")
    if empty_a or empty_b:
        print(f"WARNING: empty captures (window minimized or covered): A {empty_a}, B {empty_b}; "
              "those ticks are skipped")
    ca = {t: r for t, r in ca.items() if r.get("empty") != "1"}
    cb = {t: r for t, r in cb.items() if r.get("empty") != "1"}
    common = sorted(set(ca) & set(cb))
    same = sum(1 for t in common if ca[t]["hash"] == cb[t]["hash"])
    print(f"{len(common)} common capture ticks, {same} identical hashes")
    if args.diff_dir:
        os.makedirs(args.diff_dir, exist_ok=True)
    print(f"{'tick':>7} {'>16':>9} {'>48':>8} {'mean abs':>9} {'PSNR dB':>8}")
    for t in common:
        ia, ib = ca[t]["image"], cb[t]["image"]
        if not ia or not ib:
            continue
        a = load_bmp(os.path.join(args.a, "captures", ia))
        b = load_bmp(os.path.join(args.b, "captures", ib))
        if a.shape != b.shape:
            print(f"{t:>7} size differs {a.shape} {b.shape}")
            continue
        d = np.abs(a - b).max(axis=2)
        over16 = int((d > 16).sum())
        over48 = int((d > 48).sum())
        mse = float(((a - b).astype(np.float64) ** 2).mean())
        psnr = math.inf if mse == 0 else 10 * math.log10(255 * 255 / mse)
        print(f"{t:>7} {over16:>9} {over48:>8} {float(np.abs(a - b).mean()):>9.3f} {psnr:>8.1f}")
        if args.diff_dir:
            img = np.clip(d * 8, 0, 255).astype(np.uint8)
            out = np.dstack([img, img, img, np.full_like(img, 255)])
            header = open(os.path.join(args.a, "captures", ia), "rb").read()[:54]
            with open(os.path.join(args.diff_dir, f"diff{t:06d}.bmp"), "wb") as f:
                f.write(header)
                f.write(out.tobytes())


if __name__ == "__main__":
    sys.exit(main())
