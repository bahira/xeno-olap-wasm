const el = (id) => document.getElementById(id);

const state = { instance: null, wasmBytes: null };

async function loadWasm() {
  el('run').disabled = true;
  el('status').textContent = 'loading olap.wasm...';
  const res = await fetch('./olap.wasm');
  if (!res.ok) throw new Error(`HTTP ${res.status} for ./olap.wasm`);
  const bytes = await res.arrayBuffer();
  const mod = await WebAssembly.compile(bytes);
  const imports = WebAssembly.Module.imports(mod);
  if (imports.length) throw new Error('wasm has imports: ' + JSON.stringify(imports));
  state.instance = await WebAssembly.instantiate(mod, {});
  state.wasmBytes = bytes;
  el('imports').textContent = '0 imports';
  el('run').disabled = false;
  el('status').textContent = 'wasm loaded';
}

function readResults() {
  const ex = state.instance.exports;
  return new BigUint64Array(ex.memory.buffer, Number(ex.results_ptr()), 10);
}

function renderRun(status, ms) {
  const r = readResults();
  const logical = Number(r[1]), arena = Number(r[2]);
  el('out').textContent = [
    `status      ${status}${status === 0 ? '  (exact: compressed scan == ground truth)' : '  (MISMATCH)'}`,
    `tiles       ${Number(r[0]).toLocaleString('en-US')}  (256 rows x 64 FP32 each)`,
    `logical     ${(logical / 1073741824).toFixed(2)} GiB`,
    `compressed  ${(arena / 1048576).toFixed(2)} MiB   (x${(logical / arena).toFixed(1)})`,
    `pruned      ${Number(r[3]).toLocaleString('en-US')} / ${Number(r[0]).toLocaleString('en-US')} tiles`,
    `COUNT       ${Number(r[4]).toLocaleString('en-US')}   MAX ${(Number(r[5]) / 1000).toFixed(2)}`,
    `ground truth COUNT ${Number(r[7]).toLocaleString('en-US')}   MAX ${(Number(r[8]) / 1000).toFixed(2)}`,
    `roundtrip   ${r[6]} errors`,
    `wall        ${(ms / 1000).toFixed(2)} s`,
    `wasm memory ${(state.instance.exports.memory.buffer.byteLength / 1048576).toFixed(1)} MiB`,
  ].join('\n');
  el('status').textContent = status === 0 ? 'done - exact' : 'done - MISMATCH';
  el('run').disabled = false;
}

function runBlocking(tiles, thr) {
  const ex = state.instance.exports;
  const t0 = performance.now();
  const status = ex.run(tiles, Math.round(thr * 1000));
  renderRun(status, performance.now() - t0);
}

// Parallel build: workers compress disjoint tile ranges, the main instance
// appends the serialized chunks in order and then verifies the whole store.
function runParallel(tiles, thr) {
  const ex = state.instance.exports;
  const CHUNK = 1024;
  const nChunks = Math.ceil(tiles / CHUNK);
  const nWorkers = Math.max(1, Math.min(4, (navigator.hardwareConcurrency || 2) - 1));
  const workers = Array.from({ length: nWorkers }, () => new Worker('./worker.js'));
  const pending = new Map();
  let nextSeq = 0, dispatched = 0, appended = 0;
  const t0 = performance.now();

  const begin = ex.begin(tiles);
  if (begin) { el('status').textContent = `begin failed: ${begin}`; workers.forEach((w) => w.terminate()); el('run').disabled = false; return; }

  const finish = () => {
    workers.forEach((w) => w.terminate());
    const status = ex.finish(Math.round(thr * 1000));
    renderRun(status, performance.now() - t0);
  };

  const tryAppend = () => {
    while (pending.has(nextSeq)) {
      const buf = pending.get(nextSeq);
      pending.delete(nextSeq);
      const ptr = ex.alloc(buf.byteLength);
      if (!ptr) { el('status').textContent = 'append alloc failed'; workers.forEach((w) => w.terminate()); el('run').disabled = false; return; }
      new Uint8Array(ex.memory.buffer, ptr, buf.byteLength).set(new Uint8Array(buf));
      const st = ex.append(ptr, buf.byteLength);
      if (st) { el('status').textContent = `append failed: ${st}`; workers.forEach((w) => w.terminate()); el('run').disabled = false; return; }
      nextSeq++;
      appended++;
      el('status').textContent = `building in ${nWorkers} workers... ${appended}/${nChunks} chunks`;
      if (nextSeq === nChunks) { finish(); return; }
    }
  };

  const dispatch = (w) => {
    if (dispatched >= nChunks) return;
    const seq = dispatched++;
    const start = seq * CHUNK;
    w.postMessage({ wasm: state.wasmBytes, start, count: Math.min(CHUNK, tiles - start), seq });
  };

  workers.forEach((w) => {
    w.onmessage = (ev) => {
      const d = ev.data;
      if (d.error) {
        el('status').textContent = 'worker error: ' + d.error;
        workers.forEach((x) => x.terminate());
        el('run').disabled = false;
        return;
      }
      pending.set(d.seq, d.buf);
      tryAppend();
      dispatch(w);
    };
    dispatch(w);
  });
}

function run() {
  const tiles = Number(el('tiles').value);
  const thr = Number(el('thr').value);
  const gib = (tiles * 65536) / 1073741824;
  if (tiles > 65536 && !confirm(`Build ${gib.toFixed(0)} GiB logical in this tab? It needs ~${(tiles * 4600 / 1048576).toFixed(0)} MiB of wasm memory.`)) return;
  el('run').disabled = true;
  el('out').textContent = '';
  const parallel = typeof Worker !== 'undefined' && tiles >= 512;
  el('status').textContent = `building ${tiles} tiles (${gib.toFixed(2)} GiB logical)${parallel ? ' in workers' : ''}...`;
  // shortcut: the fallback path blocks the tab; workers cover modern browsers.
  setTimeout(() => {
    try {
      if (parallel) runParallel(tiles, thr);
      else runBlocking(tiles, thr);
    } catch (e) {
      el('status').textContent = 'error: ' + e.message;
      el('run').disabled = false;
    }
  }, 30);
}

let loadedBytes = 0;

function showQuery(status, thr, col) {
  const r = readResults();
  el('fout').textContent = [
    `status      ${status}${status === 0 ? '  (exact: compressed scan == ground truth)' : '  (MISMATCH or bad file)'}`,
    `tiles       ${Number(r[0]).toLocaleString('en-US')}`,
    `logical     ${(Number(r[1]) / 1073741824).toFixed(2)} GiB`,
    `compressed  ${(Number(r[2]) / 1048576).toFixed(2)} MiB`,
    `pruned      ${Number(r[3]).toLocaleString('en-US')} tiles`,
    `WHERE c${col} > ${thr.toFixed(2)}:  COUNT ${Number(r[4]).toLocaleString('en-US')}   MAX ${(Number(r[5]) / 1000).toFixed(2)}`,
    `ground truth:          COUNT ${Number(r[6]).toLocaleString('en-US')}   MAX ${(Number(r[7]) / 1000).toFixed(2)}`,
  ].join('\n');
}

el('file').addEventListener('change', async (ev) => {
  const file = ev.target.files[0];
  if (!file) return;
  el('frun').disabled = true;
  try {
    const buf = await file.arrayBuffer();
    const ex = state.instance.exports;
    ex.reset();
    const ptr = Number(ex.alloc(buf.byteLength));
    if (!ptr) throw new Error('wasm alloc failed');
    new Uint8Array(ex.memory.buffer, ptr, buf.byteLength).set(new Uint8Array(buf));
    const st = ex.load(ptr, buf.byteLength);
    if (st) throw new Error(`load rejected the file (status ${st})`);
    loadedBytes = buf.byteLength;
    el('fstatus').textContent = `loaded ${file.name}: ${(buf.byteLength / 1048576).toFixed(2)} MiB, CRC OK`;
    el('frun').disabled = false;
  } catch (e) {
    el('fstatus').textContent = 'load error: ' + e.message;
  }
});

el('frun').addEventListener('click', () => {
  const thr = Number(el('fthr').value);
  const col = Number(el('col').value);
  const check = loadedBytes < 64 * 1048576 ? 1 : 0;
  const status = state.instance.exports.query(Math.round(thr * 1000), col, check);
  showQuery(status, thr, col);
});

el('run').addEventListener('click', run);
loadWasm().catch((e) => { el('status').textContent = 'load error: ' + e.message; });
