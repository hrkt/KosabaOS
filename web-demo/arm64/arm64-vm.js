// Minimal host for waarm64_core.wasm (ABI 74, MIT License) running Arm64 KosabaOS.
// Pure ES module: runs both in a browser Web Worker and in Node.js headless tests.

export const ABI_VERSION = 74;
export const RAM_BASE = 0x4000_0000;
export const CONSOLE_RING = 4096;
export const SIGNAL_RX = 2;

export const Exit = Object.freeze({
  BUDGET: 0,
  PSCI: 1,
  IDLE: 2,
  TX_FULL: 3,
  UNIMPLEMENTED: 4,
  STOP: 5,
  DEVICE: 6,
});

// VmConfig u64 word offsets (waarm64 core/src/vm.rs, MAX_SPILL = 8).
const MAX_SPILL = 8;
const VM_CONFIG_WORDS = 28 + MAX_SPILL;
const CFG = {
  ramSize: 0,
  deterministic: 1,
  cntfrq: 2,
  ticksPerInsn: 3,
  devices: 4,
  ndevices: 5,
  fbWidth: 6,
  fbHeight: 7,
  jit: 8,
  features: 9,
  ncpus: 10,
  gic: 11,
  smp: 12,
  rtc: 13,
  firmware: 14,
  flashSize: 15,
  fwCfg: 16,
  fwCfgLen: 17,
  memPages: 18,
  rngSeed: 19,
  xhci: 23,
  spill: 24,
  jitBytes: 24 + MAX_SPILL,
  window: 25 + MAX_SPILL,
  windowAt: 26 + MAX_SPILL,
  fma: 27 + MAX_SPILL,
};

// KosabaOS arm64-virt layout inside 256 MiB guest RAM (0x4000_0000..0x5000_0000):
//   0x4200_0000 (offset  32 MiB): kernel.bin (Linux Arm64 Image text_offset)
//   0x4400_0000..0x4A00_0000    : KosabaOS page allocator pool (96 MiB)
//   0x4A00_0000 (offset 160 MiB): initrd (rootfs.img, outside page pool)
//   0x4FC0_0000..0x4FE0_0000    : waarm64 SimpleFB (320x240 x8r8g8b8, 2 MiB slot)
//   0x4FE0_0000..0x5000_0000    : waarm64 DTB (2 MiB slot)
const KERNEL_OFFSET = 0x0200_0000;
const INITRD_OFFSET = 0x0A00_0000;

// Scratch page offsets (1 page before guest RAM).
const S_CFG = 0;
const S_HEAP = 384;
const S_CMDLINE = 4096;

function createJitHost(memory, nowMs) {
  let table = null;
  let base = 0;
  let envImports = null;
  let scratch = new ArrayBuffer(0);
  let lastEnd = 0;
  let hi = 0;
  let disabled = false;

  return {
    bind(instance) {
      table = instance.exports.__indirect_function_table;
      base = table.length;
      envImports = { ...instance.exports, memory, table, now_ms: nowMs };
    },
    install(ptr, len, slot, _seq) {
      if (disabled || !table || !envImports) return -1;
      try {
        if (scratch.byteLength < len) {
          scratch = new ArrayBuffer(Math.max(len, 2 * scratch.byteLength, 1 << 16));
        }
        const bytes = new Uint8Array(scratch, 0, len);
        bytes.set(new Uint8Array(memory.buffer, ptr >>> 0, len));
        const mod = new WebAssembly.Module(bytes);
        const t = {};
        for (const imp of WebAssembly.Module.imports(mod)) {
          if (imp.module === 't') t[imp.name] = table.get(Number(imp.name));
        }
        const exports = new WebAssembly.Instance(mod, { env: envImports, t }).exports;
        const n = Object.keys(exports).length;
        const at = base + slot;
        if (slot < lastEnd) {
          for (let k = slot + n; k < hi; k++) table.set(base + k, null);
          hi = 0;
        }
        lastEnd = slot + n;
        hi = Math.max(hi, lastEnd);
        if (table.length < at + n) table.grow(at + n - table.length);
        for (let k = 0; k < n; k++) table.set(at + k, exports[`f${k}`]);
        return at;
      } catch (_err) {
        // Fall back cleanly to the interpreter if the engine rejects a JIT module.
        disabled = true;
        return -1;
      }
    },
    compile() {
      return 0;
    },
  };
}

function readPanicMessage(ex, memory) {
  try {
    const at = ex.panic_message() >>> 0;
    const len = Atomics.load(new Int32Array(memory.buffer, at, 1), 0);
    if (len > 0 && len <= 4096) {
      const copy = new Uint8Array(len);
      copy.set(new Uint8Array(memory.buffer, at + 4, len));
      return new TextDecoder().decode(copy);
    }
  } catch {
    // Ignore errors while reading diagnostic buffer.
  }
  return null;
}

export async function bootArm64Vm({
  wasmBytes,
  kernelBytes,
  rootfsBytes = null,
  ramSize = 256 << 20,
  heapReserve = 128 << 20,
  fbWidth = 320,
  fbHeight = 240,
  realtime = true,
  jit = 1,
  cmdline = 'console=ttyAMA0',
}) {
  if (typeof SharedArrayBuffer !== 'function') {
    throw new Error('SharedArrayBuffer is unavailable (COOP/COEP headers required)');
  }
  const kernel = kernelBytes instanceof Uint8Array ? kernelBytes : new Uint8Array(kernelBytes);
  const rootfs = rootfsBytes
    ? (rootfsBytes instanceof Uint8Array ? rootfsBytes : new Uint8Array(rootfsBytes))
    : null;

  const fbRegion = fbWidth && fbHeight ? 2 << 20 : 0;
  const maxGuestEnd = ramSize - (2 << 20) - fbRegion;
  if (KERNEL_OFFSET + kernel.length > 0x0400_0000) {
    throw new Error(`kernel.bin too large (${kernel.length} bytes)`);
  }
  if (rootfs && INITRD_OFFSET + rootfs.length > maxGuestEnd) {
    throw new Error(`rootfs.img too large (${rootfs.length} bytes)`);
  }

  const totalPages = (ramSize + heapReserve) / 65536;
  const memory = new WebAssembly.Memory({ initial: 32, maximum: totalPages, shared: true });
  const scratch = memory.grow(1) * 65536;
  const ram = memory.grow(ramSize / 65536) * 65536;

  const clockOrigin = performance.timeOrigin;
  const nowMs = () => clockOrigin + performance.now();
  const jitHost = createJitHost(memory, nowMs);

  const imports = {
    env: {
      memory,
      now_ms: nowMs,
      jit_install: (ptr, len, slot, seq) => jitHost.install(ptr, len, slot, seq),
      jit_compile: () => jitHost.compile(),
    },
    ram: {
      load: () => 0n,
      store: () => {},
      cas: () => 0n,
    },
  };

  const wasmModule = wasmBytes instanceof WebAssembly.Module
    ? wasmBytes
    : await WebAssembly.compile(wasmBytes);
  const instance = await WebAssembly.instantiate(wasmModule, imports);
  jitHost.bind(instance);
  const ex = instance.exports;

  const abi = ex.abi_version() >>> 0;
  if (abi !== ABI_VERSION) {
    throw new Error(`waarm64 ABI mismatch: got ${abi}, expected ${ABI_VERSION}`);
  }

  // Reserve the rest of the fixed memory for the core heap so memory.buffer
  // never grows or detaches after we share it with the UI thread.
  if (!ex.heap_reserve(totalPages)) {
    throw new Error(`heap_reserve(${totalPages}) failed`);
  }
  const curPages = memory.buffer.byteLength / 65536;
  if (curPages < totalPages) {
    memory.grow(totalPages - curPages);
  }

  const memBytes = new Uint8Array(memory.buffer);
  memBytes.set(kernel, ram + KERNEL_OFFSET);
  if (rootfs) {
    memBytes.set(rootfs, ram + INITRD_OFFSET);
  }

  const cmdBytes = new TextEncoder().encode(cmdline);
  memBytes.set(cmdBytes, scratch + S_CMDLINE);

  const cfg = new BigUint64Array(VM_CONFIG_WORDS);
  cfg[CFG.ramSize] = BigInt(ramSize);
  cfg[CFG.deterministic] = realtime ? 0n : 1n;
  cfg[CFG.fbWidth] = BigInt(fbWidth);
  cfg[CFG.fbHeight] = BigInt(fbHeight);
  cfg[CFG.jit] = BigInt(jit);
  cfg[CFG.ncpus] = 1n;
  cfg[CFG.rtc] = realtime ? BigInt(Date.now()) : 0n;
  cfg[CFG.memPages] = 0n;
  // Cap JIT code cache at 32 MiB so browser tabs stay lean.
  cfg[CFG.jitBytes] = BigInt(32 << 20);
  if (realtime && typeof crypto !== 'undefined' && typeof crypto.getRandomValues === 'function') {
    const seed = new BigUint64Array(4);
    crypto.getRandomValues(seed);
    cfg.set(seed, CFG.rngSeed);
  }
  new BigUint64Array(memory.buffer, scratch + S_CFG, VM_CONFIG_WORDS).set(cfg);

  const vm = ex.vm_new(ram, BigInt(ramSize), scratch + S_CFG) >>> 0;
  if (!vm) {
    throw new Error('waarm64 vm_new failed');
  }

  const bootRc = ex.vm_boot(
    vm,
    BigInt(RAM_BASE + KERNEL_OFFSET),
    BigInt(RAM_BASE + INITRD_OFFSET),
    BigInt(rootfs ? rootfs.length : 0),
    scratch + S_CMDLINE,
    cmdBytes.length,
  );
  if (bootRc !== 0) {
    throw new Error(`waarm64 vm_boot failed (rc=${bootRc})`);
  }

  const tx = ex.vm_console(vm) >>> 0;
  const rx = tx + 8 + CONSOLE_RING;
  const signal = ex.vm_signal(vm) >>> 0;
  const wake = ex.vm_cpu_signal(vm, 0) >>> 0;
  const exitAt = ex.vm_exit(vm) >>> 0;
  const fbPa = Number(ex.vm_framebuffer(vm));
  const fbAddr = fbPa ? ram + fbPa - RAM_BASE : 0;

  const u32 = new Uint32Array(memory.buffer);
  const i32 = new Int32Array(memory.buffer);
  const exitView = new BigUint64Array(memory.buffer, exitAt, 7);
  const sigView = new Int32Array(memory.buffer, signal, 1);

  const rxQueue = [];
  const encoder = new TextEncoder();

  function raise(bits) {
    Atomics.or(i32, signal >>> 2, bits);
    Atomics.notify(i32, signal >>> 2);
    Atomics.add(i32, wake >>> 2, 1);
    Atomics.notify(i32, wake >>> 2);
  }

  function pumpRx() {
    if (rxQueue.length === 0) return;
    const tail = Atomics.load(u32, (rx >>> 2) + 1);
    const start = Atomics.load(u32, rx >>> 2);
    let head = start;
    while (rxQueue.length > 0 && ((head - tail) >>> 0) < CONSOLE_RING) {
      const chunk = rxQueue[0];
      const avail = CONSOLE_RING - ((head - tail) >>> 0);
      const n = Math.min(chunk.length, avail);
      for (let k = 0; k < n; k++) {
        memBytes[rx + 8 + (((head + k) >>> 0) % CONSOLE_RING)] = chunk[k];
      }
      head = (head + n) >>> 0;
      if (n === chunk.length) rxQueue.shift();
      else rxQueue[0] = chunk.subarray(n);
    }
    if (head !== start) {
      Atomics.store(u32, rx >>> 2, head);
      raise(SIGNAL_RX);
    }
  }

  function sendInput(data) {
    const bytes = typeof data === 'string'
      ? encoder.encode(data)
      : new Uint8Array(data).slice();
    if (bytes.length > 0) rxQueue.push(bytes);
    pumpRx();
  }

  function drainBytes() {
    const head = Atomics.load(u32, tx >>> 2);
    const tail = Atomics.load(u32, (tx >>> 2) + 1);
    const n = (head - tail) >>> 0;
    if (n === 0) return new Uint8Array(0);
    const at = tail % CONSOLE_RING;
    const first = Math.min(n, CONSOLE_RING - at);
    const out = new Uint8Array(n);
    out.set(memBytes.subarray(tx + 8 + at, tx + 8 + at + first));
    if (n > first) {
      out.set(memBytes.subarray(tx + 8, tx + 8 + n - first), first);
    }
    Atomics.store(u32, (tx >>> 2) + 1, head);
    Atomics.notify(i32, (tx >>> 2) + 1);
    return out;
  }

  function step(budget) {
    pumpRx();
    let kind;
    try {
      kind = ex.vm_run(vm, BigInt(budget));
    } catch (err) {
      const panic = readPanicMessage(ex, memory);
      if (panic) {
        throw new Error(`${err.message}: waarm64 panic: ${panic}`);
      }
      throw err;
    }
    return {
      kind,
      steps: Number(exitView[1]),
      value: exitView[2],
    };
  }

  function sleepIdle(ns, maxMs = 40) {
    const none = ns === 0xffff_ffff_ffff_ffffn;
    const waitMs = none ? maxMs : Math.min(maxMs, Math.max(0, Number(ns) / 1e6));
    if (waitMs > 0 && Atomics.load(sigView, 0) === 0) {
      Atomics.wait(sigView, 0, 0, waitMs);
    }
  }

  function heapStats() {
    const out = new BigUint64Array(memory.buffer, scratch + S_HEAP, 2);
    ex.heap_stats(scratch + S_HEAP);
    return { live: Number(out[0]), peak: Number(out[1]) };
  }

  return {
    memory,
    buffer: memory.buffer,
    vm,
    tx,
    rx,
    signal,
    wake,
    fbAddr,
    fbWidth,
    fbHeight,
    sendInput,
    drainBytes,
    step,
    sleepIdle,
    heapStats,
    panicMessage: () => readPanicMessage(ex, memory),
  };
}
