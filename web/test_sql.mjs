// Loads a .xolap file and runs the SQL subset in the zero-import wasm engine.
// usage: node web/test_sql.mjs FILE.xolap "SELECT count(*), max(c3) FROM t WHERE c3 > 15"
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, resolve } from 'node:path';

const here = dirname(fileURLToPath(import.meta.url));
const file = process.argv[2];
const sql = process.argv[3] ?? 'SELECT count(*), max(c3) FROM t WHERE c3 > 15';
if (!file) { console.error('usage: node web/test_sql.mjs FILE.xolap "SQL"'); process.exit(2); }

const mod = new WebAssembly.Module(readFileSync(process.argv[4] ?? resolve(here, '../build/olap.wasm')));
if (WebAssembly.Module.imports(mod).length) { console.error('wasm imports (expected none)'); process.exit(1); }
const ex = new WebAssembly.Instance(mod, {}).exports;
const blob = readFileSync(file);
const sqlBytes = new TextEncoder().encode(sql);

ex.reset();
const filePtr = Number(ex.alloc(blob.byteLength));
if (!filePtr) { console.error('alloc failed'); process.exit(1); }
new Uint8Array(ex.memory.buffer, filePtr, blob.byteLength).set(blob);
const sqlPtr = Number(ex.alloc(sqlBytes.length));
if (!sqlPtr) { console.error('alloc failed'); process.exit(1); }
new Uint8Array(ex.memory.buffer, sqlPtr, sqlBytes.length).set(sqlBytes);

const loadStatus = ex.load(filePtr, blob.byteLength);
if (loadStatus) { console.error(`load failed: ${loadStatus}`); process.exit(1); }
const status = ex.sql(sqlPtr, sqlBytes.length, 1);
const r = new BigUint64Array(ex.memory.buffer, Number(ex.results_ptr()), 10);
const a = (i) => BigInt.asIntN(64, r[i]);
console.log(`SQL ntiles=${r[0]} n_aggs=${r[8]} pruned=${r[3]} agg0=${a(4)} agg1=${a(5)} agg2=${a(6)} agg3=${a(7)} status=${status}`);
if (status !== 0) process.exit(1);
