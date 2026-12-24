let ex = null;

self.onmessage = async (e) => {
  const { wasm, start, count, seq } = e.data;
  try {
    if (!ex) {
      const mod = await WebAssembly.compile(wasm);
      ex = (await WebAssembly.instantiate(mod, {})).exports;
    }
    const st = ex.build_range(start, count);
    if (st) throw new Error('build_range status ' + st);
    const ptr = Number(ex.chunk_ptr());
    const len = Number(ex.chunk_len());
    const buf = ex.memory.buffer.slice(ptr, ptr + len);
    self.postMessage({ seq, buf }, [buf]);
  } catch (err) {
    self.postMessage({ seq, error: String(err) });
  }
};
