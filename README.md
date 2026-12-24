# xeno-olap-wasm

**16 GiB of logical data, exact `WHERE` scans, ~1.2 GiB of RAM, zero-import WebAssembly.**

An independent, scalar reimplementation of the XENO-OLAP-16G idea from
[bahira/xeno-dna](https://github.com/bahira/xeno-dna) (MIT). A logical table of
`NTILES x 256 rows x 64 FP32 columns` is stored losslessly in 64 KiB tiles:

- the first row raw, then a 64-dim rotation predictor;
- order-preserving float deltas with 2-bit codes (`0`, `-1`, `+1`, escape) and
  zigzag varint exceptions;
- per-tile max exponent and **per-column min/max zone maps**.

A scan of `WHERE col > threshold` skips a tile without decompressing it when
its zone map cannot contain a match. Pruning is exact: a skipped tile cannot
contain a match, and the CLI checks `COUNT`/`MAX` against a full decompressed
scan. A SQL subset runs on top: `SELECT count(*), min(cN), max(cN), sum(cN)
FROM t WHERE cond AND cond ...`.

The same C file compiles natively (gcc) and to `wasm32` freestanding with
**zero imports** (Zig/clang, `-nostdlib`), so the engine runs in a browser tab.
A persistent `.xolap` format (64-byte header, offsets, emax, zone maps, arena,
CRC32C) means a store is packed once and queried later, natively or in wasm.
The page can also build in parallel: Web Workers compress disjoint tile ranges
and the main instance appends their serialized chunks in order (the ABI is
tested in Node; the Worker plumbing itself needs a browser).

## Measured

One machine (Windows, 2C/4T Intel, no CUDA), scalar single-threaded code.
Timings vary with load; only deterministic fields are asserted. Both builds
use `-O3` (`-msimd128` for wasm) and the native/wasm outputs are identical.

| run | logical | stored | ratio | pruned | result | time |
|---|---|---|---|---|---|---|
| native synthetic, full raw-scan ground truth | 256 MiB | 16.95 MiB | x15.1 | 99.8535% | COUNT 6 / MAX 43.70 | ~2 s |
| native synthetic, 16 GiB | 16.00 GiB | 1,085.00 MiB + 128 MiB zone maps | x15.1 | 99.9374% | COUNT 164 / MAX 45.40 | 16.85 s |
| wasm32 (Node) synthetic | 256 MiB | 16.95 MiB | x15.1 | 99.8535% | COUNT 6 / MAX 43.70 | 0.45 s |
| CSV demo (10,000 rows x 8 cols) | 2.5 MiB | 0.48 MiB | x5.2 | 29/40 tiles | COUNT 11 / MAX 35.00 | < 0.1 s |
| DuckDB benchmark, 200k rows | 14.49 MiB CSV | 9.90 MiB .xolap | 68.3% of CSV | - | COUNT 201 / MAX 35.00 | pack 1.13 s |

The native and wasm runs produce **identical** `PARAMS`/`QUERY` lines (same
compressed arena, same pruning, same COUNT/MAX); CI diffs them.

A note from the fuzzer: NaN payloads produced by the rotation predictor are not
bit-reproducible across optimization contexts, which broke bit-exact roundtrips
of arbitrary float patterns at `-O3`. The predictor now canonicalizes NaN in
both directions; the source value itself is still carried exactly by the delta,
so roundtrips are bit-exact for every 32-bit pattern (verified natively and in
wasm).

## Benchmark vs DuckDB (honest)

`python tools/bench_duckdb.py --rows 200000`, best-of-3 for the table query:

| query | time |
|---|---|
| xeno-olap pack (once) | 1.13 s |
| xeno-olap compressed query | 0.071 s |
| DuckDB directly on the CSV | 2.329 s |
| DuckDB on a materialized table | 0.003 s |

So this prototype beats DuckDB on a cold CSV scan, and loses badly (about 20x)
once DuckDB has a table in memory. The compression on this sinusoid CSV is only
68% (the synthetic tile benchmark reaches x15.1). The script reports timings and
checks that the results are equal; it never asserts a speedup.

## Format

`.xolap` = 64-byte header (`XOLAP01`, version, ntiles, rows, cols, arena bytes,
index bytes, CRC32C) + index (`u64 offsets`, `u8 emax`, `f32 zmin[64]`,
`f32 zmax[64]` per tile) + compressed arena. CRC32C covers index + arena.

## Build and run

```bash
make native
./build/olap_native --tiles 4096 --scan-gt   # synthetic, checked against a raw scan
./build/olap_native --tiles 262144            # the full 16 GiB case
./build/olap_native fuzz 30                  # codec roundtrip on random bit patterns

python tools/make_csv.py build/demo.csv --rows 10000 --cols 8
./build/olap_native pack build/demo.csv build/demo.xolap
./build/olap_native info build/demo.xolap
./build/olap_native query build/demo.xolap --thr 15 --col 3
./build/olap_native sql build/demo.xolap "SELECT count(*), max(c3), min(c1), sum(c0) FROM t WHERE c3 > 15 AND c1 > -5"

make wasm ZIG="python -m ziglang"
node web/test_wasm.mjs 4096 15              # asserts zero wasm imports
node web/test_load.mjs build/demo.xolap 15 3 1   # loads the .xolap in wasm

python -m http.server -d web                # copy build/olap.wasm to web/ first
```

`web/index.html` is the client-side console: run the synthetic generator at
several sizes, or load a `.xolap` file and query it, all in the tab.

## CI

`.github/workflows/ci.yml`:

- **native**: gcc build; 256 MiB case with full raw-scan ground truth; full
  16 GiB case; CSV pack/info/query; SQL subset checked against a full scan;
  codec fuzzing;
- **wasm**: Zig build; Node run asserting zero imports; native/wasm `PARAMS`
  diff; wasm fuzzing; parallel-build ABI test (worker ranges appended in order
  must equal a single-instance run); `.xolap` packed natively and queried in
  wasm with a `QUERY` diff; SQL cross-checked native vs wasm;
- **bench**: DuckDB comparison, reported only.

`.github/workflows/pages.yml` deploys the console to GitHub Pages.

## Not done yet

The full SQL layer (OR, joins, projection, a real parser), Python/npm packages,
and out-of-core streaming are still open. See the top-10 list in the issue
discussions.

## Honest limits

- The dataset is synthetic (smooth rotating tiles plus rare injected faults);
  the CSV path is real but simple.
- It is a scalar reimplementation, **not byte-compatible** with `xeno-dna`'s
  AVX2/OpenMP streams, and its numbers are not the original gate's numbers.
- One threshold predicate per query; CSV only, at most 64 columns, padded with
  zeros to 64; no joins and no SQL parser.
- The 16 GiB build in a tab is single-threaded when workers are unavailable and
  blocks the UI; with workers the tab stays responsive but peak memory is
  higher (one wasm instance per worker). The Worker plumbing is not covered by
  CI, only the wasm ABI it drives.
- No GPU or CUDA path is claimed or tested here.

## Repeated on DGX Spark (GB10, aarch64, scalar native, warm page cache)

| logical | stored arena | pruned | query | time |
|---:|---:|---:|---|---:|
| 0.25 GiB (4096 tiles) | 16.95 MiB | 99.8535% | COUNT=6 MAX=43.70 | 0.12 s |
| 16.00 GiB (262144 tiles) | 1,085.00 MiB | 99.9374% | COUNT=164 MAX=45.40 | 6.67 s |
| 64.00 GiB (1048576 tiles) | 4,340.01 MiB | 99.9385% | COUNT=645 MAX=45.40 | 27.06 s |

All three matched full ground truth with `errs=0`; the 64 GiB logical table fits in
4.3 GiB of unified LPDDR5X. Time scales linearly with tile count (scalar single-threaded
loop, memory bandwidth not yet the bound).
