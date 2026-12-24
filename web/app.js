const el = (id) => document.getElementById(id);

const state = { instance: null };

async function loadWasm() {
  el('run').disabled = true;
  el('status').textContent = 'loading olap.wasm...';
  const res = await fetch('./olap.wasm');
  if (!res.ok) throw new Error(`HTTP ${res.status} for ./olap.wasm`);
  const mod = await WebAssembly.compile(await res.arrayBuffer());
  const imports = WebAssembly.Module.imports(mod);
  if (imports.length) throw new Error('wasm has imports: ' + JSON.stringify(imports));
  state.instance = await WebAssembly.instantiate(mod, {});
  el('imports').textContent = '0 imports';
  el('run').disabled = false;
  el('status').textContent = 'wasm loaded';
}

function run() {
  const tiles = Number(el('tiles').value);
  const thr = Number(el('thr').value);
  const gib = (tiles * 65536) / 1073741824;
  if (tiles > 65536 && !confirm(`Build ${gib.toFixed(0)} GiB logical in this tab? It takes a while and needs ~${(tiles * 4600 / 1048576).toFixed(0)} MiB of wasm memory.`)) return;
  el('run').disabled = true;
  el('status').textContent = `building ${tiles} tiles (${gib.toFixed(2)} GiB logical)... the tab is blocked during the run`;
  el('out').textContent = '';
  // shortcut: the build blocks the tab; move it to a Web Worker if it becomes interactive-critical.
  setTimeout(() => {
    try {
      const ex = state.instance.exports;
      const t0 = performance.now();
      const status = ex.run(tiles, Math.round(thr * 1000));
      const ms = performance.now() - t0;
      const r = new BigUint64Array(ex.memory.buffer, Number(ex.results_ptr()), 10);
      const logical = Number(r[1]), arena = Number(r[2]);
      el('out').textContent = [
        `status      ${status}${status === 0 ? '  (exact: compressed scan == ground truth)' : '  (MISMATCH)'}`,
        `tiles       ${Number(r[0]).toLocaleString('en-US')}  (256 rows x 64 FP32 each)`,
        `logical     ${(logical / 1073741824).toFixed(2)} GiB`,
        `compressed  ${(arena / 1048576).toFixed(2)} MiB   (x${(logical / arena).toFixed(1)})`,
        `pruned      ${Number(r[3]).toLocaleString('en-US')} / ${Number(r[0]).toLocaleString('en-US')} tiles (${(100 * Number(r[3]) / Number(r[0])).toFixed(4)}%)`,
        `WHERE val > ${thr.toFixed(2)}:  COUNT ${Number(r[4]).toLocaleString('en-US')}   MAX ${(Number(r[5]) / 1000).toFixed(2)}`,
        `ground truth:                  COUNT ${Number(r[7]).toLocaleString('en-US')}   MAX ${(Number(r[8]) / 1000).toFixed(2)}`,
        `roundtrip   ${r[6]} errors`,
        `wall        ${(ms / 1000).toFixed(2)} s`,
        `wasm memory ${(ex.memory.buffer.byteLength / 1048576).toFixed(1)} MiB`,
      ].join('\n');
      el('status').textContent = status === 0 ? 'done - exact' : 'done - MISMATCH';
    } catch (e) {
      el('status').textContent = 'error: ' + e.message;
    } finally {
      el('run').disabled = false;
    }
  }, 30);
}

el('run').addEventListener('click', run);

let loadedBytes = 0;

function showQuery(status, thr, col) {
  const ex = state.instance.exports;
  const r = new BigUint64Array(ex.memory.buffer, Number(ex.results_ptr()), 10);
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

loadWasm().catch((e) => { el('status').textContent = 'load error: ' + e.message; });
