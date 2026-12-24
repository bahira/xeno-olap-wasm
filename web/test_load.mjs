// Loads a .xolap file into the zero-import wasm engine and runs a checked query.
// usage: node web/test_load.mjs FILE.xolap [thr] [col] [check]
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, resolve } from 'node:path';

const here = dirname(fileURLToPath(import.meta.url));
const file = process.argv[2];
if (!file) { console.error('usage: node web/test_load.mjs FILE.xolap [thr] [col] [check]'); process.exit(2); }
const thrMilli = Math.round(Number(process.argv[3] ?? 15) * 1000);
const col = Number(process.argv[4] ?? -1);
const check = Number(process.argv[5] ?? 1);

const mod = new WebAssembly.Module(readFileSync(resolve(here, '../build/olap.wasm')));
const imports = WebAssembly.Module.imports(mod);
if (imports.length) { console.error('wasm imports (expected none):', imports); process.exit(1); }
const blob = readFileSync(file);
const ex = new WebAssembly.Instance(mod, {}).exports;
ex.reset();
const ptr = ex.alloc(blob.byteLength);
if (!ptr) { console.error('alloc failed'); process.exit(1); }
new Uint8Array(ex.memory.buffer, ptr, blob.byteLength).set(blob);
const loadStatus = ex.load(ptr, blob.byteLength);
const queryStatus = loadStatus ? 0 : ex.query(thrMilli, col, check);
const r = new BigUint64Array(ex.memory.buffer, Number(ex.results_ptr()), 10);
const status = loadStatus ? 4 + loadStatus : queryStatus;
console.log(`QUERY ntiles=${r[0]} col=${col} thr_milli=${thrMilli} pruned=${r[3]} count=${r[4]} max_milli=${r[5]} gt_count=${r[6]} gt_max_milli=${r[7]} status=${status}`);
console.log(`LOAD status=${loadStatus} | wasm_memory=${(ex.memory.buffer.byteLength / 1048576).toFixed(1)} MiB`);
if (status !== 0) process.exit(1);
