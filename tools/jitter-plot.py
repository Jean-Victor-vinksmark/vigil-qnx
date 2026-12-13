#!/usr/bin/env python3
"""jitter-plot.py — draw Vigil jitter histograms (CSV) as one SVG chart.

    tools/jitter-plot.py docs/jitter/qnx-rest.csv docs/jitter/qnx-hog.csv \
        -o docs/jitter/qnx.svg --title "vitals-core lateness, QNX 8.0 (QEMU)"

Reads the CSV written by `core-probe -H` (QNX) or `linux-compare` (Linux):

    # vigil jitter histogram
    # system=qnx label=rest ticks=15000 seconds=60.0 max_us=63
    lower_us,upper_us,count
    0,10,14210
    ...

Each file becomes one step line: x = lateness of the tick in microseconds,
y = share of ticks in that 10 us bucket, on a log scale so the rare late
ticks (the tail, which is what matters for a real-time loop) stay visible.
Under the plot, a table gives p50 / p99 / p99.9 / max for each file, so the
numbers can be read without relying on colour. Hovering a step shows its
bucket and count.

Python 3 standard library only. With --png, also writes a PNG through
rsvg-convert or ImageMagick if one of them is installed.

SPDX-License-Identifier: Apache-2.0
"""
import argparse
import math
import os
import shutil
import subprocess
import sys
from xml.sax.saxutils import escape

# Validated categorical slots 1-2 (blue, orange) on a white surface; the
# second series is also dashed, so identity never rests on colour alone.
COLOURS = ["#257de0", "#f47230", "#00b894", "#f2a600", "#7a3fb5"]
DASHES = ["", "6 4", "2 3", "8 3 2 3", "12 3"]
TEXT, TEXT2, GRID, SURFACE = "#191919", "#666666", "#e7e7e7", "#ffffff"


def read_csv(path):
    meta, rows = {}, []
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            if line.startswith("#"):
                for tok in line[1:].split():
                    if "=" in tok:
                        k, v = tok.split("=", 1)
                        meta[k] = v
                continue
            if line.startswith("lower_us"):
                continue
            lo, hi, n = line.split(",")
            rows.append((int(lo), int(hi) if hi else None, int(n)))
    if not rows:
        sys.exit(f"{path}: no histogram rows")
    total = sum(n for _, _, n in rows)
    label = meta.get("label", os.path.splitext(os.path.basename(path))[0]).replace("_", " ")
    system = meta.get("system", "")
    name = f"{system} {label}".strip() if system and system not in label else label
    return {"name": name, "rows": rows, "total": total, "meta": meta}


def percentile(series, q):
    """Upper edge (us) of the bucket holding the q-quantile; None = overflow."""
    want = math.ceil(series["total"] * q)
    acc = 0
    for lo, hi, n in series["rows"]:
        acc += n
        if acc >= want:
            return hi
    return None


def max_us(series):
    """Upper edge of the last non-empty bucket (4000 for the overflow one)."""
    last = 0
    for lo, hi, n in series["rows"]:
        if n:
            last = hi if hi is not None else lo
    return last


def max_text(series):
    overflow = series["rows"][-1][1] is None and series["rows"][-1][2] > 0
    if overflow:
        m = series["meta"].get("max_us")
        return f"{m} µs" if m and m.isdigit() and int(m) >= 4000 else "≥ 4000 µs"
    m = max_us(series)
    return f"< {m} µs" if m else "0"


def fmt_us(v):
    return "≥ 4000 µs" if v is None else f"≤ {v} µs"


def svg_chart(series, title, xmax):
    W, ml, mr, mb = 760, 70, 20, 60
    # legend above the plot: position of each entry, on as many rows as needed
    legend, lx, row = [], ml, 0
    for s in series:
        width = 46 + 8 * len(s["name"])
        if lx > ml and lx + width > W:
            lx, row = ml, row + 1
        legend.append((lx, 60 + 18 * row))
        lx += width
    mt = 70 + 18 * row
    H = 350 + mt
    table_h = 26 + 22 * len(series)
    pw, ph = W - ml - mr, H - mt - mb
    total_h = H + table_h + 20

    shares = [n / s["total"] for s in series for _, _, n in s["rows"] if n and s["total"]]
    ymin_exp = math.floor(math.log10(min(shares))) if shares else -6
    ymin_exp = max(ymin_exp, -7)
    ymax_exp = 0

    def x(us):
        return ml + pw * min(us, xmax) / xmax

    def y(share):
        if share <= 0:
            return mt + ph
        e = max(math.log10(share), ymin_exp)
        return mt + ph * (ymax_exp - e) / (ymax_exp - ymin_exp)

    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{total_h}" '
           f'viewBox="0 0 {W} {total_h}" font-family="system-ui, -apple-system, Segoe UI, '
           f'Roboto, sans-serif" font-size="13">',
           f'<rect width="100%" height="100%" fill="{SURFACE}"/>',
           f'<text x="{ml}" y="26" font-size="17" font-weight="600" fill="{TEXT}">'
           f'{escape(title)}</text>',
           f'<text x="{ml}" y="46" fill="{TEXT2}">Share of 4 ms ticks by how late the loop woke '
           f'up (10 µs buckets, log scale)</text>']

    # grid and axes
    for e in range(ymin_exp, ymax_exp + 1):
        yy = y(10 ** e)
        out.append(f'<line x1="{ml}" x2="{ml + pw}" y1="{yy:.1f}" y2="{yy:.1f}" '
                   f'stroke="{GRID}" stroke-width="1"/>')
        lab = "100 %" if e >= 0 else ("{:.%df} %%" % max(0, -e - 2)).format(10.0 ** (e + 2))
        out.append(f'<text x="{ml - 8}" y="{yy + 4:.1f}" text-anchor="end" '
                   f'fill="{TEXT2}">{lab}</text>')
    step = nice_step(xmax)
    v = 0
    while v <= xmax + 1e-9:
        xx = x(v)
        out.append(f'<line x1="{xx:.1f}" x2="{xx:.1f}" y1="{mt + ph}" y2="{mt + ph + 5}" '
                   f'stroke="{TEXT2}"/>')
        out.append(f'<text x="{xx:.1f}" y="{mt + ph + 20}" text-anchor="middle" '
                   f'fill="{TEXT2}">{v:g}</text>')
        v += step
    out.append(f'<line x1="{ml}" x2="{ml + pw}" y1="{mt + ph}" y2="{mt + ph}" stroke="{TEXT2}"/>')
    out.append(f'<text x="{ml + pw / 2}" y="{mt + ph + 42}" text-anchor="middle" '
               f'fill="{TEXT}">lateness of the tick (µs)</text>')

    # One step line per series. Empty buckets are not drawn (on a log scale
    # they would drop to the floor and turn the tail into a comb): each run
    # of consecutive non-empty buckets is one step line, and a lone bucket
    # gets a marker so a single late tick stays visible.
    for i, s in enumerate(series):
        col, dash = COLOURS[i % len(COLOURS)], DASHES[i % len(DASHES)]
        dash_attr = f' stroke-dasharray="{dash}"' if dash else ""
        runs, run, hovers = [], [], []
        for lo, hi, n in s["rows"]:
            if lo >= xmax or n == 0:
                if run:
                    runs.append(run)
                    run = []
                if lo >= xmax:
                    break
                continue
            share = n / s["total"]
            x0, x1 = x(lo), x(hi if hi is not None else xmax)
            run.append((x0, x1, y(share)))
            hovers.append(f'<rect x="{x0:.1f}" y="{mt}" width="{max(x1 - x0, 1):.1f}" '
                          f'height="{ph}" fill="transparent"><title>{escape(s["name"])}: '
                          f'{lo}–{hi if hi is not None else "∞"} µs: {n} ticks '
                          f'({100 * share:.3g} %)</title></rect>')
        if run:
            runs.append(run)
        for r in runs:
            pts = [p for x0, x1, yy in r for p in ((x0, yy), (x1, yy))]
            d = " ".join(f"{'M' if k == 0 else 'L'}{px:.1f},{py:.1f}"
                         for k, (px, py) in enumerate(pts))
            out.append(f'<path d="{d}" fill="none" stroke="{col}" stroke-width="2"{dash_attr}/>')
            if len(r) == 1:
                x0, x1, yy = r[0]
                out.append(f'<circle cx="{(x0 + x1) / 2:.1f}" cy="{yy:.1f}" r="4" fill="{col}" '
                           f'stroke="{SURFACE}" stroke-width="2"/>')
        out += hovers
        overflow = sum(n for lo, hi, n in s["rows"] if lo >= xmax)
        if overflow:
            out.append(f'<text x="{ml + pw - 4}" y="{mt + 14 + 16 * i}" text-anchor="end" '
                       f'fill="{TEXT}">{escape(s["name"])}: {overflow} tick(s) beyond '
                       f'{xmax:g} µs</text>')

    for i, s in enumerate(series):
        lx, ly = legend[i]
        col, dash = COLOURS[i % len(COLOURS)], DASHES[i % len(DASHES)]
        dash_attr = f' stroke-dasharray="{dash}"' if dash else ""
        out.append(f'<line x1="{lx}" x2="{lx + 26}" y1="{ly}" y2="{ly}" stroke="{col}" '
                   f'stroke-width="3"{dash_attr}/>')
        out.append(f'<text x="{lx + 32}" y="{ly + 4}" fill="{TEXT}">{escape(s["name"])}</text>')

    # table view: the numbers, colour-free
    ty = H + 6
    cols = [ml, ml + 210, ml + 300, ml + 390, ml + 490, ml + 590]
    heads = ["series", "ticks", "p50", "p99", "p99.9", "max"]
    for cx, h in zip(cols, heads):
        out.append(f'<text x="{cx}" y="{ty}" font-weight="600" fill="{TEXT}">{h}</text>')
    for i, s in enumerate(series):
        yy = ty + 22 * (i + 1)
        cells = [s["name"], str(s["total"]), fmt_us(percentile(s, 0.5)),
                 fmt_us(percentile(s, 0.99)), fmt_us(percentile(s, 0.999)),
                 max_text(s)]
        for cx, c in zip(cols, cells):
            out.append(f'<text x="{cx}" y="{yy}" fill="{TEXT}">{escape(c)}</text>')
    out.append("</svg>")
    return "\n".join(out)


def nice_step(xmax):
    raw = xmax / 8
    mag = 10 ** math.floor(math.log10(raw))
    for m in (1, 2, 5, 10):
        if raw <= m * mag:
            return m * mag
    return 10 * mag


def to_png(svg_path):
    png = os.path.splitext(svg_path)[0] + ".png"
    if shutil.which("rsvg-convert"):
        cmd = ["rsvg-convert", "-z", "2", "-o", png, svg_path]
    elif shutil.which("magick"):
        cmd = ["magick", "-density", "192", svg_path, png]
    elif shutil.which("convert"):
        cmd = ["convert", "-density", "192", svg_path, png]
    else:
        print("no rsvg-convert or ImageMagick: SVG only", file=sys.stderr)
        return None
    if subprocess.run(cmd).returncode != 0:
        print(f"{cmd[0]} failed: SVG only", file=sys.stderr)
        return None
    return png


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("csv", nargs="+", help="histogram CSV files (one series each)")
    ap.add_argument("-o", "--output", required=True, help="SVG file to write")
    ap.add_argument("--title", default="vitals-core: lateness of the 250 Hz loop")
    ap.add_argument("--xmax", type=float, default=0,
                    help="x-axis limit in µs (default: fit the data, at most 4000)")
    ap.add_argument("--png", action="store_true", help="also write a PNG next to the SVG")
    args = ap.parse_args()

    series = [read_csv(p) for p in args.csv]
    xmax = args.xmax or min(4000, max(50, max(max_us(s) for s in series) * 1.15))
    with open(args.output, "w", encoding="utf-8") as f:
        f.write(svg_chart(series, args.title, xmax))
    print(f"wrote {args.output}")
    if args.png:
        png = to_png(args.output)
        if png:
            print(f"wrote {png}")

    # The same numbers as a Markdown table, for the docs.
    print("\n| series | ticks | p50 | p99 | p99.9 | max |\n|---|---|---|---|---|---|")
    for s in series:
        print(f"| {s['name']} | {s['total']} | {fmt_us(percentile(s, 0.5))} | "
              f"{fmt_us(percentile(s, 0.99))} | {fmt_us(percentile(s, 0.999))} | "
              f"{max_text(s)} |")


if __name__ == "__main__":
    main()
