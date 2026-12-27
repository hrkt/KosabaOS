// Dedicated Web Worker running Arm64 KosabaOS inside waarm64_core.wasm.
import { Exit, bootArm64Vm } from './arm64-vm.js';

let stopped = false;

self.onmessage = (e) => {
  if (e.data && e.data.type === 'stop') {
    stopped = true;
  }
};

function status(text) {
  self.postMessage({ type: 'status', text });
}

async function fetchRequired(url, label) {
  const resp = await fetch(url);
  if (!resp.ok) {
    throw new Error(`Failed to fetch ${label} (${resp.status})`);
  }
  return new Uint8Array(await resp.arrayBuffer());
}

async function fetchOptional(url) {
  try {
    const resp = await fetch(url);
    if (resp.ok) return new Uint8Array(await resp.arrayBuffer());
  } catch {
    // Fallback to embedded ramdisk when rootfs.img is absent.
  }
  return null;
}

async function main() {
  try {
    status('Downloading waarm64_core.wasm, kernel.bin, rootfs.img...');
    const [wasmBytes, kernelBytes, rootfsBytes] = await Promise.all([
      fetchRequired('./waarm64_core.wasm', 'waarm64_core.wasm'),
      fetchRequired('./kernel.bin', 'kernel.bin'),
      fetchOptional('./rootfs.img'),
    ]);

    status('Initializing Arm64 VM (waarm64)...');
    const vm = await bootArm64Vm({
      wasmBytes,
      kernelBytes,
      rootfsBytes,
      ramSize: 256 << 20,
      heapReserve: 128 << 20,
      fbWidth: 320,
      fbHeight: 240,
      realtime: true,
      jit: 1,
    });

    // Share the fixed SharedArrayBuffer with the UI thread so keyboard input
    // wakes the VM with zero latency and SimpleFB renders directly at 60 fps.
    self.postMessage({
      type: 'ready',
      buffer: vm.buffer,
      rx: vm.rx,
      signal: vm.signal,
      wake: vm.wake,
      fbAddr: vm.fbAddr,
      fbWidth: vm.fbWidth,
      fbHeight: vm.fbHeight,
    });

    const flushTx = () => {
      const out = vm.drainBytes();
      if (out.length > 0) {
        self.postMessage({ type: 'tx', data: out }, [out.buffer]);
      }
    };

    const runSlice = () => {
      if (stopped) return;
      const sliceStart = performance.now();
      try {
        while (!stopped) {
          const r = vm.step(500_000);
          flushTx();

          if (r.kind === Exit.IDLE) {
            vm.sleepIdle(r.value, 35);
            // Yield once after sleeping so incoming worker messages are processed.
            break;
          }
          if (r.kind === Exit.PSCI || r.kind === Exit.STOP) {
            self.postMessage({ type: 'halted', kind: r.kind, value: Number(r.value) });
            return;
          }
          if (r.kind === Exit.UNIMPLEMENTED) {
            self.postMessage({
              type: 'error',
              message: `Unimplemented AArch64 instruction (value=0x${r.value.toString(16)})`,
            });
            return;
          }
          if (performance.now() - sliceStart >= 20) {
            break;
          }
        }
      } catch (err) {
        flushTx();
        self.postMessage({ type: 'error', message: String(err && err.message ? err.message : err) });
        return;
      }
      if (!stopped) setTimeout(runSlice, 0);
    };

    runSlice();
  } catch (err) {
    self.postMessage({ type: 'error', message: String(err && err.message ? err.message : err) });
  }
}

main();
