// Exercises the worker-side ABI: one wasm instance builds ranges and serializes
// chunks, a second instance appends them in order and finalizes. The result must
// equal a plain single-instance run().
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, resolve } from 'node:path';

const here = dirname(fileURLToPath(import.meta.url));
const tiles = Number(process.argv[2] ?? 4096);
const thrMilli = Math.round(Number(process.argv[3] ?? 15) * 1000);
const chunk = Number(process.argv[4] ?? 1000);
const wasmPath = process.argv[5] ?? resolve(here, '../build/olap.wasm');

const mod = new WebAssembly.Module(readFileSync(wasmPath));
if (WebAssembly.Module.imports(mod).length) { console.error('wasm imports (expected none)'); process.exit(1); }
const main = new WebAssembly.Instance(mod, {}).exports;
const work = new WebAssembly.Instance(mod, {}).exports;

const fail = (msg) => { console.error(msg); process.exit(1); };

const t0 = performance.now();
const b = main.begin(tiles);
if (b) fail(`begin: ${b}`);
for (let start = 0; start < tiles; start += chunk) {
  const n = Math.min(chunk, tiles - start);
  const st = work.build_range(start, n);
  if (st) fail(`build_range(${start}, ${n}): ${st}`);
  const ptr = Number(work.chunk_ptr());
  const len = Number(work.chunk_len());
  const dst = Number(main.alloc(len));
  if (!dst) fail('alloc failed');
  new Uint8Array(main.memory.buffer, dst, len).set(new Uint8Array(work.memory.buffer, ptr, len));
  const ap = main.append(dst, len);
  if (ap) fail(`append: ${ap}`);
}
const status = main.finish(thrMilli);
const ms = performance.now() - t0;
const r = new BigUint64Array(main.memory.buffer, Number(main.results_ptr()), 10);

const ref = new WebAssembly.Instance(mod, {}).exports;
const refStatus = ref.run(tiles, thrMilli);
const rr = new BigUint64Array(ref.memory.buffer, Number(ref.results_ptr()), 10);
let mismatches = 0;
for (let i = 0; i < 9; i++) if (r[i] !== rr[i]) { console.error(`field ${i}: parallel ${r[i]} != run ${rr[i]}`); mismatches++; }
if (status !== refStatus) { console.error(`status: parallel ${status} != run ${refStatus}`); mismatches++; }

console.log(`PARALLEL tiles=${tiles} chunk=${chunk} wall_ms=${ms.toFixed(1)} status=${status} ` +
            `arena=${r[2]} pruned=${r[3]} count=${r[4]} max_milli=${r[5]} errs=${r[6]}`);
if (mismatches) process.exit(1);
console.log('parallel ABI == single-instance run (9 fields + status)');
