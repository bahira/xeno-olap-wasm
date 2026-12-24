#!/usr/bin/env python3
"""Generate a deterministic FP32 CSV for xeno-olap-wasm tests and benchmarks.

Columns are smooth sinusoids (so the tile predictor has something to chew on)
with a few deterministic outliers in one column, so a threshold query matches.
"""
import argparse
import math


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--rows", type=int, default=10000)
    ap.add_argument("--cols", type=int, default=8)
    ap.add_argument("--outlier-col", type=int, default=3)
    args = ap.parse_args()
    if not 1 <= args.cols <= 64:
        ap.error("--cols must be in 1..64")
    with open(args.path, "w", encoding="utf-8", newline="\n") as f:
        f.write(",".join(f"c{c}" for c in range(args.cols)) + "\n")
        for r in range(args.rows):
            vals = [math.sin(r * 0.001 * (c + 1)) * (c + 1) for c in range(args.cols)]
            if r % 997 == 0:
                vals[args.outlier_col] = 25.0 + (r % 11)
            f.write(",".join(f"{v:.6f}" for v in vals) + "\n")


if __name__ == "__main__":
    main()
