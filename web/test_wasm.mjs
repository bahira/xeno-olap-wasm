import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, resolve } from 'node:path';

const here = dirname(fileURLToPath(import.meta.url));
const tiles = Number(process.argv[2] ?? 4096);
const thrMilli = Math.round(Number(process.argv[3] ?? 15) * 1000);
const wasmPath = process.argv[4] ?? resolve(here, '../build/olap.wasm');

const mod = new WebAssembly.Module(readFileSync(wasmPath));
const imports = WebAssembly.Module.imports(mod);
if (imports.length) {
  console.error('wasm imports (expected none):', imports);
  process.exit(1);
}
const ex = new WebAssembly.Instance(mod, {}).exports;
const fuzzBad = ex.fuzz(30);
if (fuzzBad !== 0) { console.error(`wasm fuzz failed: ${fuzzBad} bad tiles`); process.exit(1); }
const t0 = performance.now();
const status = ex.run(tiles, thrMilli);
const ms = performance.now() - t0;
const r = new BigUint64Array(ex.memory.buffer, Number(ex.results_ptr()), 10);
console.log(`PARAMS tiles=${r[0]} thr_milli=${thrMilli} logical_bytes=${r[1]} arena_bytes=${r[2]} pruned=${r[3]} count=${r[4]} max_milli=${r[5]} errs=${r[6]} gt_count=${r[7]} gt_max_milli=${r[8]} status=${status}`);
console.log(`WASM imports=0 | wall=${(ms / 1000).toFixed(2)} s | wasm_memory=${(ex.memory.buffer.byteLength / 1048576).toFixed(1)} MiB`);
if (status !== 0) process.exit(1);
