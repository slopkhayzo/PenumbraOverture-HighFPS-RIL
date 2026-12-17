"""Inspect and edit recordings made by the plugin's [Session] recorder.

Usage:
  python tools/input_recording.py info <recording>
  python tools/input_recording.py trim <recording> --to <tick|escape> [--out <name>]

<recording> is research/recordings/<name> (with or without an extension).
trim keeps ticks 0 .. N-1 (N = the given tick, or the first Escape key press),
rewrites .input and .track, and copies .sav and .session.txt; without --out the
recording is trimmed in place (the original is kept as <name>.untrimmed.*).

Format (src/session_format.cpp): "POIR", version, ticks per second, event
size, seed (u32 each); then records: 0x01 tick u32; 0x02 poll has u8 [+event];
0x03 relative mouse x i32, y i32, buttons u8; 0xFF end.
"""

import argparse
import os
import shutil
import struct
import sys

SDLK_ESCAPE = 27
SDLK_F9 = 290
KEY_NAMES = {27: "escape", 32: "space", 304: "lshift", 306: "lctrl", 9: "tab", 13: "return",
             282: "f1", 290: "f9", 292: "f11"}


def base_of(path):
    for ext in (".input", ".track", ".sav", ".session.txt"):
        if path.endswith(ext):
            return path[: -len(ext)]
    return path


def parse(path):
    data = open(path, "rb").read()
    if data[:4] != b"POIR":
        raise SystemExit(f"{path}: not a recording")
    header = struct.unpack_from("<IIII", data, 4)
    event_size = header[2]
    ticks, p, complete = [], 20, False
    while p < len(data):
        tag = data[p]
        p += 1
        if tag == 0xFF:
            complete = True
            break
        if tag == 1:
            ticks.append([])
            p += 4
        elif tag == 2:
            has = data[p]
            event = data[p + 1: p + 1 + event_size] if has else b""
            ticks[-1].append(("poll", event))
            p += 1 + (event_size if has else 0)
        elif tag == 3:
            x, y, b = struct.unpack_from("<iiB", data, p)
            ticks[-1].append(("rel", (x, y, b)))
            p += 9
        else:
            raise SystemExit(f"{path}: unknown tag {tag} at byte {p - 1}")
    return header, ticks, complete


def write(path, header, ticks):
    out = bytearray(b"POIR" + struct.pack("<IIII", *header))
    for index, calls in enumerate(ticks):
        out += b"\x01" + struct.pack("<I", index)
        for kind, value in calls:
            if kind == "poll":
                out += b"\x02" + (b"\x01" + value if value else b"\x00")
            else:
                out += b"\x03" + struct.pack("<iiB", *value)
    out += b"\xff"
    open(path, "wb").write(out)


def key_downs(calls):
    for kind, value in calls:
        if kind == "poll" and value and value[0] == 2:
            yield struct.unpack_from("<i", value, 8)[0]


def info(base):
    header, ticks, complete = parse(base + ".input")
    rate = header[1]
    print(f"{base}: {len(ticks)} ticks = {len(ticks) / rate:.1f} s at {rate} Hz, seed {header[3]}, "
          f"{'complete' if complete else 'cut short'}")
    counts, markers, escapes, mouse = {}, [], [], 0
    for index, calls in enumerate(ticks):
        for key in key_downs(calls):
            counts[key] = counts.get(key, 0) + 1
            if key == SDLK_F9:
                markers.append(index)
            if key == SDLK_ESCAPE:
                escapes.append(index)
        mouse += sum(abs(v[0]) + abs(v[1]) for k, v in calls if k == "rel")
    names = ", ".join(f"{KEY_NAMES.get(k, chr(k) if 32 < k < 127 else k)} x{n}" for k, n in sorted(counts.items()))
    print(f"key presses: {names or 'none'}")
    print(f"mouse counts: {mouse}")
    print(f"F9 markers at ticks: {markers or 'none'}")
    print(f"Escape at ticks: {escapes or 'none'}")


def trim(base, to, out):
    header, ticks, _ = parse(base + ".input")
    if to == "escape":
        stop = next((i for i, calls in enumerate(ticks) if SDLK_ESCAPE in key_downs(calls)), None)
        if stop is None:
            raise SystemExit("no Escape key press in the recording")
    else:
        stop = int(to)
    if not 0 < stop <= len(ticks):
        raise SystemExit(f"tick {stop} is outside 1..{len(ticks)}")
    target = os.path.join(os.path.dirname(base), out) if out else base
    if not out:
        for ext in (".input", ".track"):
            shutil.copyfile(base + ext, base + ".untrimmed" + ext)
    else:
        for ext in (".sav", ".session.txt"):
            if os.path.exists(base + ext):
                shutil.copyfile(base + ext, target + ext)
    track = open(base + ".track").read().splitlines()
    write(target + ".input", header, ticks[:stop])
    kept = [track[0]] + [line for line in track[1:] if line and int(line.split(",")[0]) < stop]
    open(target + ".track", "w", newline="\n").write("\n".join(kept) + "\n")
    with open(target + ".session.txt", "a") as f:
        f.write(f"trimmed_to={stop}\n")
    print(f"{target}: kept ticks 0..{stop - 1} ({stop / header[1]:.1f} s)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)
    sub.add_parser("info").add_argument("recording")
    t = sub.add_parser("trim")
    t.add_argument("recording")
    t.add_argument("--to", required=True, help="first tick to drop, or 'escape'")
    t.add_argument("--out", help="name of a new recording instead of trimming in place")
    args = ap.parse_args()
    base = base_of(args.recording)
    if args.command == "info":
        info(base)
    else:
        trim(base, args.to, args.out)


if __name__ == "__main__":
    sys.exit(main())
