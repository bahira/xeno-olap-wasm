# xeno-olap-wasm

**16 GiB of logical data, exact `WHERE` scans, ~1.1 GiB of RAM, zero-import WebAssembly.**

An independent, scalar reimplementation of the XENO-OLAP-16G idea from
[bahira/xeno-dna](https://github.com/bahira/xeno-dna) (MIT). A logical table of
`NTILES x 256 rows x 64 FP32 columns` is stored losslessly in 64 KiB tiles:

- the first row raw, then a 64-dim rotation predictor;
- order-preserving float deltas with 2-bit codes (`0`, `-1`, `+1`, escape) and
  zigzag varint exceptions;
- one max-exponent byte per tile.

A scan of `WHERE val > threshold` uses that envelope to **skip a tile without
decompressing it** when `2^(emax-126) <= threshold`. Pruning is exact: a skipped
tile cannot contain a match, so `COUNT` and `MAX` equal a full raw scan.

The same C file compiles natively (gcc) and to `wasm32` freestanding with
**zero imports** (Zig/clang, `-nostdlib`), so the whole engine runs in a browser
tab with no JS glue inside the wasm binary.

## Measured

One machine (Windows, 2C/4T Intel, no CUDA), scalar single-threaded code.
Timings vary with load; only the deterministic fields are asserted.

| run | tiles | logical | compressed | ratio | tiles pruned | COUNT / MAX | time |
|---|---|---|---|---|---|---|---|
| native, full raw-scan ground truth | 4,096 | 256 MiB | 16.95 MiB | x15.1 | 99.8535% | 6 / 43.70 | 0.43 s |
| native | 262,144 | **16.00 GiB** | **1,085.00 MiB** | **x15.1** | **99.9374%** | 164 / 45.40 | 32.77 s |
| wasm32 (Node) | 4,096 | 256 MiB | 16.95 MiB | x15.1 | 99.8535% | 6 / 43.70 | 2.06 s |
| wasm32 (Node) | 262,144 | 16.00 GiB | 1,085.00 MiB | x15.1 | 99.9374% | 164 / 45.40 | 422.50 s |

The native and wasm runs produce **identical** `PARAMS` lines at both sizes
(same compressed arena, same pruning, same COUNT/MAX); CI diffs them.

## Build and run

```bash
make native
./build/olap_native --tiles 4096 --scan-gt   # checks the compressed scan against a full raw scan
./build/olap_native --tiles 262144            # the full 16 GiB case

make wasm ZIG="python -m ziglang"
node web/test_wasm.mjs 4096 15                # asserts zero wasm imports

python -m http.server -d web                  # then copy build/olap.wasm to web/ and open the page
```

`web/index.html` is the client-side console: pick a size, run, and read the
metrics (logical GiB, compressed MiB, pruning, COUNT/MAX, wasm memory).

## CI

`.github/workflows/ci.yml`:

- **native**: builds with gcc, runs the 256 MiB case with full raw-scan ground
  truth, then the full 16 GiB case;
- **wasm**: builds `wasm32` with Zig, runs it in Node (asserting zero imports),
  and diffs the wasm `PARAMS` line against the native one.

`.github/workflows/pages.yml` deploys the console to GitHub Pages.

## Honest limits

- The dataset is synthetic (smooth rotating tiles plus rare injected faults),
  not a real database; this is a format/engine prototype.
- It is a scalar reimplementation, **not byte-compatible** with `xeno-dna`'s
  AVX2/OpenMP streams, and its numbers are not the original gate's numbers.
- "SQL" here means one threshold predicate over the tile column: no parser,
  no joins, no column selection.
- The 16 GiB build in a tab is single-threaded, blocks the UI and took 422.5 s
  in Node (1,091.5 MiB of wasm memory); the page warns before running it.
- No GPU or CUDA path is claimed or tested here.
