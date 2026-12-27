#!/usr/bin/env node
// Headless verification of the Arm64 KosabaOS WebAssembly demo (waarm64_core.wasm).
// Boots the actual assembled files in web-demo/demo/arm64/ (waarm64_core.wasm,
// kernel.bin, rootfs.img), checks serial console output, /usr/bin tools from
// DTB initrd, and live SimpleFB (320x240) framebuffer rendering.

import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { Exit, bootArm64Vm } from './arm64-vm.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const demoDir = process.argv[2] || path.resolve(__dirname, '../demo/arm64');
const expectHash = process.argv[3] || '';

const wasmPath = path.join(demoDir, 'waarm64_core.wasm');
const kernelPath = path.join(demoDir, 'kernel.bin');
const rootfsPath = path.join(demoDir, 'rootfs.img');

for (const p of [wasmPath, kernelPath, rootfsPath]) {
  if (!fs.existsSync(p)) {
    console.error(`verify-arm64-demo: missing ${p}`);
    process.exit(1);
  }
}

const t0 = performance.now();
const vm = await bootArm64Vm({
  wasmBytes: fs.readFileSync(wasmPath),
  kernelBytes: fs.readFileSync(kernelPath),
  rootfsBytes: fs.readFileSync(rootfsPath),
  ramSize: 256 << 20,
  heapReserve: 128 << 20,
  fbWidth: 320,
  fbHeight: 240,
  realtime: true,
  jit: 1,
});

const decoder = new TextDecoder();
let log = '';
let totalSteps = 0;

function runUntil(predicate, timeoutMs, label) {
  const deadline = performance.now() + timeoutMs;
  while (performance.now() < deadline) {
    const r = vm.step(2_000_000);
    totalSteps += r.steps;
    const out = vm.drainBytes();
    if (out.length > 0) {
      log += decoder.decode(out, { stream: true });
    }
    if (predicate(log)) return;
    if (r.kind === Exit.IDLE) {
      vm.sleepIdle(r.value, 10);
    } else if (r.kind === Exit.PSCI || r.kind === Exit.STOP || r.kind === Exit.UNIMPLEMENTED) {
      throw new Error(`VM exited early during ${label}: kind=${r.kind} value=${r.value}`);
    }
  }
  throw new Error(`Timed out waiting for ${label}.\n--- Last 1500 chars ---\n${log.slice(-1500)}`);
}

function sendCommand(cmd) {
  const before = log.length;
  vm.sendInput(`${cmd}\r`);
  runUntil((s) => {
    const tail = s.slice(before);
    return tail.includes('\nnish> ') || tail.includes('\r\nnish> ') || tail.endsWith('nish> ');
  }, 20_000, `command: ${cmd}`);
  return log.slice(before);
}

try {
  // 1. Wait for initial nish> prompt.
  runUntil((s) => s.includes('nish> '), 30_000, 'initial boot prompt');

  const bootMs = performance.now() - t0;
  const checks = [
    ['SimpleFB DTB probe', /dtb: fb 0x[0-9a-f]+ 320x240/],
    ['SimpleFB display init', /display: simplefb 320x240/],
    ['DTB initrd rootfs', /dtb: initrd 0x0*4a000000/],
    ['/usr mounted from initrd', /\[kfs\] \/usr mounted/],
  ];
  for (const [name, re] of checks) {
    if (!re.test(log)) {
      throw new Error(`Boot check failed (${name}): pattern ${re} not found.\n${log}`);
    }
  }

  // 2. Verify uname (and optional git hash).
  const unameOut = sendCommand('uname');
  if (!unameOut.includes('KosabaOS')) {
    throw new Error(`uname check failed: ${unameOut}`);
  }
  if (expectHash && !unameOut.includes(expectHash)) {
    throw new Error(`uname hash mismatch (expected ${expectHash}): ${unameOut}`);
  }

  // 3. Verify /usr/bin tools from initrd.
  const lsOut = sendCommand('ls /usr/bin | wc -l');
  const countMatch = lsOut.match(/\b(\d+)\b/);
  const toolCount = countMatch ? Number(countMatch[1]) : 0;
  if (toolCount < 40) {
    throw new Error(`Expected >= 40 tools in /usr/bin, got ${toolCount}: ${lsOut}`);
  }

  // 4. Verify pipeline + /usr/bin/tr and Arm64 iwac execution.
  const trOut = sendCommand('echo wasm_arm64_ok | tr a-z A-Z');
  if (!trOut.includes('WASM_ARM64_OK')) {
    throw new Error(`tr pipeline check failed: ${trOut}`);
  }
  const iwacOut = sendCommand('iwac --version');
  if (!iwacOut.includes('iwac')) {
    throw new Error(`iwac --version check failed: ${iwacOut}`);
  }

  // 5. Verify SimpleFB framebuffer actually receives non-zero rendered pixels.
  sendCommand('vt both');
  sendCommand('echo SIMPLEFB_RENDER_OK');
  const fbPixels = new Uint32Array(vm.buffer, vm.fbAddr, vm.fbWidth * vm.fbHeight);
  let nonZero = 0;
  for (let i = 0; i < fbPixels.length; i++) {
    if ((fbPixels[i] & 0x00ffffff) !== 0) nonZero++;
  }
  if (nonZero < 100) {
    throw new Error(`SimpleFB pixel check failed: only ${nonZero} non-zero pixels`);
  }

  const totalMs = performance.now() - t0;
  const heap = vm.heapStats();
  console.log(
    `verify-arm64-demo: PASS ` +
    `(boot=${bootMs.toFixed(0)}ms, total=${totalMs.toFixed(0)}ms, ` +
    `steps=${totalSteps}, /usr/bin=${toolCount}, fb_lit_pixels=${nonZero}, ` +
    `heap_peak=${(heap.peak / (1024 * 1024)).toFixed(1)}MiB)`,
  );
} catch (err) {
  console.error(`verify-arm64-demo: FAIL: ${err.message}`);
  process.exit(1);
}
