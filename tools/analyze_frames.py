"""Judder metrics from the plugin's frame trace (frames.csv).

Usage:
  python tools/analyze_frames.py <run dir or frames.csv> [more ...]
         [--session-only] [--by-marker] [--ticks A-B] [--max-interval MS]

A level load is one frame of seconds: over a few thousand ticks it adds most of
a millisecond to the tick excess. Use --max-interval 100 for clips with a load.

Per run (and per F9 segment with --by-marker):
  fps, present interval p50/p95/p99/max, 1% low;
  tick frames (frames in which a fixed tick ran) against the others: their
  mean present interval and the difference, the "tick excess" (the judder:
  about U + RL today, the target with a render thread is about 0);
  first frames (frames whose session tick differs from the previous frame's)
  against the others: "first-show excess". With ticks beside the frames, the
  frame a tick ends in and the frame that first shows it are different ones;
  both have to cost nothing extra;
  mean main-thread time per part (tick, render list, OnDraw, scene, swap);
  pacing error: how far the shown simulation time advanced minus how far the
  present time advanced, per frame (what the eye sees as uneven motion).
"""

import argparse
import csv
import math
import os
import sys


def load(path):
    if os.path.isdir(path):
        path = os.path.join(path, "frames.csv")
    rows = []
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            rows.append({
                "interval": float(r["interval_us"]) / 1000.0,
                "ticks": int(r["ticks"]),
                "tick": float(r["tick_us"]) / 1000.0,
                "renderlist": float(r["renderlist_us"]) / 1000.0,
                "ondraw": float(r["ondraw_us"]) / 1000.0,
                "scene": float(r["scene_us"]) / 1000.0,
                "swap": float(r["swap_us"]) / 1000.0,
                "rlgfx": float(r.get("rl_graphics_us") or 0) / 1000.0,
                "shown": float(r["shown_ms"]) if r["shown_ms"] else math.nan,
                "session_tick": int(r["session_tick"]),
                "markers": int(r["markers"]),
            })
    return path, rows


def pct(values, p):
    if not values:
        return math.nan
    s = sorted(values)
    k = min(len(s) - 1, max(0, int(math.ceil(p / 100.0 * len(s))) - 1))
    return s[k]


def mean(values):
    return sum(values) / len(values) if values else math.nan


def metrics(rows):
    # The first row of a segment has no previous present.
    rows = [r for r in rows if r["interval"] > 0]
    if not rows:
        return None
    intervals = [r["interval"] for r in rows]
    total = sum(intervals)
    tick_rows = [r for r in rows if r["ticks"] > 0]
    free_rows = [r for r in rows if r["ticks"] == 0]
    m = {
        "frames": len(rows),
        "seconds": total / 1000.0,
        "fps": len(rows) / (total / 1000.0) if total > 0 else math.nan,
        "p50": pct(intervals, 50),
        "p95": pct(intervals, 95),
        "p99": pct(intervals, 99),
        "max": max(intervals),
        "low1": 1000.0 / pct(intervals, 99),
        "tick_frames": len(tick_rows),
        "tick_interval": mean([r["interval"] for r in tick_rows]),
        "free_interval": mean([r["interval"] for r in free_rows]),
        "tick_p50": pct([r["interval"] for r in tick_rows], 50),
        "tick_p99": pct([r["interval"] for r in tick_rows], 99),
        "free_p50": pct([r["interval"] for r in free_rows], 50),
        "free_p99": pct([r["interval"] for r in free_rows], 99),
    }
    m["tick_excess"] = m["tick_interval"] - m["free_interval"]
    first, later = [], []
    for prev, cur in zip(rows, rows[1:]):
        if cur["session_tick"] >= 0 and prev["session_tick"] >= 0:
            (first if cur["session_tick"] != prev["session_tick"] else later).append(cur["interval"])
    m["show_excess"] = mean(first) - mean(later)
    for part in ("tick", "renderlist", "ondraw", "scene", "swap", "rlgfx"):
        m[part] = mean([r[part] for r in rows])
        m[part + "_in_tick_frames"] = mean([r[part] for r in tick_rows])
    errors = []
    for prev, cur in zip(rows, rows[1:]):
        a, b = prev["shown"], cur["shown"]
        if math.isnan(a) or math.isnan(b):
            continue
        advance = b - a
        if advance < 0 or advance > 100:
            continue  # reset or discontinuity
        errors.append(abs(advance - cur["interval"]))
    m["pacing_samples"] = len(errors)
    m["pacing_p50"] = pct(errors, 50)
    m["pacing_p99"] = pct(errors, 99)
    m["pacing_over_1ms"] = (sum(1 for e in errors if e > 1.0) / len(errors)) if errors else math.nan
    return m


ROWS = [
    ("frames", "frames", "{:.0f}"),
    ("seconds", "seconds", "{:.1f}"),
    ("fps", "FPS", "{:.1f}"),
    ("low1", "1% low FPS", "{:.1f}"),
    ("p50", "interval p50 ms", "{:.3f}"),
    ("p95", "interval p95 ms", "{:.3f}"),
    ("p99", "interval p99 ms", "{:.3f}"),
    ("max", "interval max ms", "{:.3f}"),
    ("tick_frames", "frames with a tick", "{:.0f}"),
    ("tick_interval", "interval, tick frames ms", "{:.3f}"),
    ("free_interval", "interval, other frames ms", "{:.3f}"),
    ("tick_excess", "TICK EXCESS ms (means)", "{:.3f}"),
    ("show_excess", "FIRST-SHOW EXCESS ms (means)", "{:.3f}"),
    ("tick_p50", "tick frames p50 ms", "{:.3f}"),
    ("tick_p99", "tick frames p99 ms", "{:.3f}"),
    ("free_p50", "other frames p50 ms", "{:.3f}"),
    ("free_p99", "other frames p99 ms", "{:.3f}"),
    ("tick_in_tick_frames", "tick (U) ms, tick frames", "{:.3f}"),
    ("renderlist_in_tick_frames", "render list (RL) ms, tick frames", "{:.3f}"),
    ("rlgfx_in_tick_frames", "  of which UpdateGraphics ms", "{:.3f}"),
    ("ondraw", "OnDraw ms", "{:.3f}"),
    ("scene", "scene render (R) ms", "{:.3f}"),
    ("swap", "swap ms", "{:.3f}"),
    ("pacing_p50", "pacing error p50 ms", "{:.3f}"),
    ("pacing_p99", "pacing error p99 ms", "{:.3f}"),
    ("pacing_over_1ms", "pacing error > 1 ms", "{:.1%}"),
]


def show(columns):
    names = [c[0] for c in columns]
    width = max(12, *(len(n) for n in names))
    label_width = max(len(r[1]) for r in ROWS)
    print(" " * label_width + "  " + "  ".join(n.rjust(width) for n in names))
    for key, label, fmt in ROWS:
        cells = []
        for _, m in columns:
            v = m.get(key, math.nan) if m else math.nan
            cells.append(("-" if isinstance(v, float) and math.isnan(v) else fmt.format(v)).rjust(width))
        print(label.ljust(label_width) + "  " + "  ".join(cells))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--session-only", action="store_true", help="only frames of the played/recorded session")
    ap.add_argument("--by-marker", action="store_true", help="one column per F9 segment")
    ap.add_argument("--ticks", help="only session ticks A-B (inclusive), e.g. 420-3127")
    ap.add_argument("--max-interval", type=float, default=0,
                    help="drop frames longer than this many ms (level loads); 0 keeps all")
    ap.add_argument("--skip", type=int, default=30,
                    help="frames to drop at the start of a session (the load's last frames); default 30")
    args = ap.parse_args()
    columns = []
    for p in args.paths:
        path, rows = load(p)
        name = os.path.basename(os.path.dirname(path)) or path
        if args.session_only:
            rows = [r for r in rows if r["session_tick"] >= 0][args.skip:]
        if args.ticks:
            lo, hi = (int(v) for v in args.ticks.split("-"))
            rows = [r for r in rows if lo <= r["session_tick"] <= hi]
        if args.max_interval > 0:
            rows = [r for r in rows if r["interval"] <= args.max_interval]
        if args.by_marker:
            for marker in sorted({r["markers"] for r in rows}):
                columns.append((f"{name[-20:]}#{marker}", metrics([r for r in rows if r["markers"] == marker])))
        else:
            columns.append((name[-28:], metrics(rows)))
    show(columns)


if __name__ == "__main__":
    sys.exit(main())
