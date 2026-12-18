// Loads lab.wasm (the C++ cluster lab) in a browser or in Node and exposes it
// as a small JSON API. No dependencies.

const enc = new TextEncoder();
const dec = new TextDecoder();

export class LabModule {
  static async load(source) {
    let bytes = source;
    if (typeof source === "string" || source instanceof URL) {
      bytes = await (await fetch(source)).arrayBuffer();
    }
    const mod = new LabModule();
    let memory = null;
    let stderrLine = "";
    const wasi = {
      // only stderr/stdout writes are ever made (assert messages); print them
      fd_write(fd, iovs, iovsLen, nwrittenPtr) {
        const view = new DataView(memory.buffer);
        let total = 0;
        for (let i = 0; i < iovsLen; i++) {
          const ptr = view.getUint32(iovs + i * 8, true);
          const len = view.getUint32(iovs + i * 8 + 4, true);
          stderrLine += dec.decode(new Uint8Array(memory.buffer, ptr, len));
          total += len;
        }
        const lines = stderrLine.split("\n");
        stderrLine = lines.pop();
        for (const l of lines) console.error("[lab]", l);
        view.setUint32(nwrittenPtr, total, true);
        return 0;
      },
      fd_close: () => 0,
      fd_seek: () => 70, // ESPIPE
    };
    const { instance } = await WebAssembly.instantiate(bytes, { wasi_snapshot_preview1: wasi });
    memory = instance.exports.memory;
    instance.exports._initialize();
    mod.ex = instance.exports;
    return mod;
  }

  newSession() {
    return new LabSession(this, this.ex.medic_session_new());
  }

  _string(s) {
    const b = enc.encode(s + "\0");
    const p = this.ex.medic_alloc(b.length);
    new Uint8Array(this.ex.memory.buffer, p, b.length).set(b);
    return p;
  }

  _read(p) {
    const mem = new Uint8Array(this.ex.memory.buffer);
    let end = p;
    while (mem[end] !== 0) end++;
    return dec.decode(mem.subarray(p, end));
  }
}

export class LabSession {
  constructor(mod, id) {
    this.mod = mod;
    this.id = id;
  }

  // synchronous; in the browser this runs inside a worker (see lab-worker.js)
  callSync(method, args = {}) {
    const m = this.mod._string(method);
    const a = this.mod._string(JSON.stringify(args));
    try {
      return JSON.parse(this.mod._read(this.mod.ex.medic_call(this.id, m, a)));
    } finally {
      this.mod.ex.medic_free(m);
      this.mod.ex.medic_free(a);
    }
  }

  async call(method, args = {}) {
    return this.callSync(method, args);
  }

  free() {
    this.mod.ex.medic_session_free(this.id);
  }
}
