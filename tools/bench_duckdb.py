#!/usr/bin/env python3
"""Honest head-to-head: xeno-olap vs DuckDB on the same CSV.

Not apples to apples: DuckDB parses the CSV on every query, while xeno-olap
pays a one-time pack and then scans the compressed store. Both DuckDB modes
are reported (CSV direct, and a materialized table = the fair "load once"
analog). Timings are reported, never asserted; only result equality is checked.
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time

import duckdb


def timed(fn):
    t0 = time.perf_counter()
    out = fn()
    return out, time.perf_counter() - t0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", type=int, default=200000)
    ap.add_argument("--cols", type=int, default=8)
    ap.add_argument("--col", type=int, default=3)
    ap.add_argument("--thr", type=float, default=15.0)
    ap.add_argument("--olap", default="./build/olap_native")
    args = ap.parse_args()

    work = tempfile.mkdtemp(prefix="xeno-olap-bench-")
    csv = os.path.join(work, "data.csv")
    xolap = os.path.join(work, "data.xolap")
    subprocess.run([sys.executable, "tools/make_csv.py", csv,
                    "--rows", str(args.rows), "--cols", str(args.cols),
                    "--outlier-col", str(args.col)], check=True)

    _, pack_s = timed(lambda: subprocess.run([args.olap, "pack", csv, xolap],
                                             check=True, capture_output=True))
    out, query_s = timed(lambda: subprocess.run(
        [args.olap, "query", xolap, "--thr", str(args.thr), "--col", str(args.col), "--no-check"],
        check=True, capture_output=True, text=True).stdout)
    fields = dict(kv.split("=", 1) for kv in out.split()[1:])
    xeno_count, xeno_max = int(fields["count"]), int(fields["max_milli"]) / 1000.0

    con = duckdb.connect()
    sql = f"SELECT count(*), max(c{args.col}) FROM read_csv_auto('{csv}') WHERE c{args.col} > ?"
    (csv_count, csv_max), csv_s = timed(lambda: con.execute(sql, [args.thr]).fetchone())

    con.execute(f"CREATE TABLE t AS SELECT * FROM read_csv_auto('{csv}')")
    sql_t = f"SELECT count(*), max(c{args.col}) FROM t WHERE c{args.col} > ?"
    best = min(timed(lambda: con.execute(sql_t, [args.thr]).fetchone())[1] for _ in range(3))

    csv_bytes = os.path.getsize(csv)
    xolap_bytes = os.path.getsize(xolap)
    print(f"rows={args.rows} cols={args.cols} predicate=c{args.col} > {args.thr}")
    print(f"  CSV on disk         {csv_bytes / 1048576:8.2f} MiB")
    print(f"  .xolap on disk      {xolap_bytes / 1048576:8.2f} MiB  ({100 * xolap_bytes / csv_bytes:.1f}% of CSV)")
    print(f"  xeno pack           {pack_s:8.2f} s")
    print(f"  xeno query          {query_s:8.3f} s  COUNT={xeno_count} MAX={xeno_max}")
    print(f"  duckdb CSV query    {csv_s:8.3f} s  COUNT={csv_count} MAX={csv_max}")
    print(f"  duckdb table query  {best:8.3f} s  (best of 3, after load)")
    print("  note: timings are single runs on one machine; only COUNT/MAX equality is checked.")
    ok = xeno_count == csv_count == int(csv_count) and abs(xeno_max - float(csv_max)) < 1e-6
    print(f"  results equal: {'YES' if ok else 'NO'}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
