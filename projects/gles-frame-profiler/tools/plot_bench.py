#!/usr/bin/env python3
"""Plot terrain_bench results: frame time (and GPU time, if measured) against triangles.

usage: python3 tools/plot_bench.py results/<run>/bench.csv   -> results/<run>/bench.png
"""
import csv
import sys
from collections import defaultdict
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip())
        return 1
    path = Path(sys.argv[1])
    rows = list(csv.DictReader(path.open()))
    panels = sorted({(r["scenario"], f'{r["width"]}x{r["height"]}') for r in rows},
                    key=lambda p: (p[0], -int(p[1].split("x")[0])))
    fig, axes = plt.subplots(1, len(panels), figsize=(6 * len(panels), 4.5), squeeze=False)
    for ax, (scenario, res) in zip(axes[0], panels):
        series = defaultdict(list)
        for r in rows:
            if (r["scenario"], f'{r["width"]}x{r["height"]}') == (scenario, res):
                series[r["method"]].append(r)
        for method, rs in sorted(series.items()):
            rs.sort(key=lambda r: float(r["triangles_median"]))
            x = [float(r["triangles_median"]) / 1e3 for r in rs]
            line, = ax.plot(x, [float(r["frame_ms_median"]) for r in rs], "o-", label=f"{method} frame")
            if all(r["gpu_ms_median"] for r in rs):
                ax.plot(x, [float(r["gpu_ms_median"]) for r in rs], "s--", color=line.get_color(),
                        alpha=0.6, label=f"{method} GPU")
            for xi, r in zip(x, rs):
                ax.annotate(r["param"], (xi, float(r["frame_ms_median"])), textcoords="offset points",
                            xytext=(4, 4), fontsize=8)
        ax.set_title(f"{scenario}, {res}")
        ax.set_xlabel("triangles per frame (thousands)")
        ax.set_ylabel("ms (median)")
        ax.grid(True, alpha=0.3)
        ax.legend(fontsize=8)
    fig.suptitle("terrain_bench: tess K / clip n against triangles")
    fig.tight_layout()
    png = path.with_suffix(".png")
    fig.savefig(png, dpi=110)
    print(png)
    return 0


if __name__ == "__main__":
    sys.exit(main())
