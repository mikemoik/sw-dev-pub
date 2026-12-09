#!/usr/bin/env python3
"""Plot terrain_bench results, one row per terrain: frame time (and GPU time, if measured)
against triangles per path and resolution, then the error (p95, %) against triangles per path,
then for the stream method the CPU time of the clipmap update (median and max) per path.

usage: python3 tools/plot_bench.py results/<run>/bench.csv   -> results/<run>/bench.png
"""
import csv
import sys
from collections import defaultdict
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402


def res(r):
    return f'{r["width"]}x{r["height"]}'


def series(ax, rows, y, style, label, annotate):
    by_method = defaultdict(list)
    for r in rows:
        by_method[f'{r["method"]} {r["upload"]}' if r.get("upload") else r["method"]].append(r)
    for method, rs in sorted(by_method.items()):
        rs.sort(key=lambda r: float(r["triangles_median"]))
        x = [float(r["triangles_median"]) / 1e3 for r in rs]
        ys = [max(float(r[y]), 1e-3) for r in rs]  # floor for the log axis of the error
        line, = ax.plot(x, ys, style, label=f"{method} {label}")
        if y == "frame_ms_median" and all(r["gpu_ms_median"] for r in rs):
            ax.plot(x, [float(r["gpu_ms_median"]) for r in rs], "s--", color=line.get_color(), alpha=0.6,
                    label=f"{method} GPU")
        if annotate:
            for xi, r in zip(x, rs):
                ax.annotate(r["param"], (xi, max(float(r[y]), 1e-3)), textcoords="offset points", xytext=(4, 4), fontsize=8)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip())
        return 1
    path = Path(sys.argv[1])
    rows = list(csv.DictReader(path.open()))
    for r in rows:
        r.setdefault("terrain", "hills")
    terrains = list(dict.fromkeys(r["terrain"] for r in rows))
    timing = sorted({(r["scenario"], res(r)) for r in rows}, key=lambda p: (p[0], -int(p[1].split("x")[0])))
    error = sorted({(r["scenario"], res(r)) for r in rows if r.get("err_p95_pct")})
    stream = sorted({r["scenario"] for r in rows if r.get("upload_ms_median")})
    cols = len(timing) + len(error) + len(stream)
    widest = max((int(r["width"]) for r in rows if r.get("upload_ms_median")), default=0)
    fig, axes = plt.subplots(len(terrains), cols, figsize=(5 * cols, 4 * len(terrains)), squeeze=False)
    for row, terrain in zip(axes, terrains):
        for ax, (scenario, size) in zip(row, timing):
            sel = [r for r in rows if (r["terrain"], r["scenario"], res(r)) == (terrain, scenario, size)]
            series(ax, sel, "frame_ms_median", "o-", "frame", True)
            ax.set_title(f"{terrain}: {scenario}, {size}")
            ax.set_ylabel("ms (median)")
        for ax, (scenario, size) in zip(row[len(timing):], error):
            sel = [r for r in rows if (r["terrain"], r["scenario"], res(r)) == (terrain, scenario, size)
                   and r.get("err_p95_pct")]
            series(ax, sel, "err_p95_pct", "o-", "err p95", True)
            ax.set_yscale("log")
            ax.set_title(f"{terrain}: {scenario}, {size}, error")
            ax.set_ylabel("distance error p95 (%)")
        for ax, scenario in zip(row[len(timing) + len(error):], stream):
            sel = [r for r in rows if (r["terrain"], r["scenario"]) == (terrain, scenario)
                   and r.get("upload_ms_median") and int(r["width"]) == widest]
            series(ax, sel, "upload_ms_median", "o-", "update med", True)
            series(ax, sel, "upload_ms_max", "^:", "update max", False)
            ax.set_yscale("log")
            ax.set_title(f"{terrain}: {scenario}, stream update")
            ax.set_ylabel("CPU ms per frame")
        for ax in row:
            ax.set_xlabel("triangles per frame (thousands)")
            ax.grid(True, alpha=0.3)
            ax.legend(fontsize=8)
    fig.suptitle("terrain_bench: tess K / clip n against triangles")
    fig.tight_layout()
    png = path.with_suffix(".png")
    fig.savefig(png, dpi=90)
    print(png)
    return 0


if __name__ == "__main__":
    sys.exit(main())
