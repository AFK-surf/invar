// IVDELTA1. All integers are little endian. Hashes on the wire are raw bytes.
export const MAGIC = "IVDELTA1";
export const CHUNK_MAX = 1 << 20;
export const DEFAULT_MAX_OUTPUT = 64 << 20;
export const DEFAULT_STALL_TIMEOUT_MS = 15000;

function check(ok, message) {
  if (!ok) throw new Error(message);
}

const view = bytes => new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, "0")).join("");
const sha = async bytes => hex(new Uint8Array(await crypto.subtle.digest("SHA-256", bytes)));

export function parseDeltaHeader(delta) {
  check(delta.length >= 88, "Truncated delta header");
  check(String.fromCharCode(...delta.subarray(0, 8)) === MAGIC, "Bad delta magic");
  const data = view(delta);
  const oldSize = Number(data.getBigUint64(8, true));
  const newSize = Number(data.getBigUint64(48, true));
  check(Number.isSafeInteger(oldSize) && Number.isSafeInteger(newSize) && newSize > 0,
    "Invalid delta size");
  return { oldSize, oldSha256: hex(delta.subarray(16, 48)),
    newSize, newSha256: hex(delta.subarray(56, 88)) };
}

// Shared by the synchronous build tool and the asynchronous Web decoder.
// A block can end anywhere, even in the middle of a signed record field.
export function* decodeBlocks(old, delta, header, maxOutputBytes = DEFAULT_MAX_OUTPUT) {
  check(header.oldSize === old.length, "Wrong base size");
  check(Number.isSafeInteger(maxOutputBytes) && header.newSize <= maxOutputBytes,
    "Output exceeds limit");
  const output = new Uint8Array(header.newSize);
  const data = view(delta);
  const control = new Uint8Array(24);
  const fields = view(control);
  let remaining = 2 * header.newSize + 24 * 1024;
  let pos = 88, used = 0, src = 0, dst = 0, diff = 0, extra = 0, seek = 0;
  for (;;) {
    check(pos + 8 <= delta.length, "Missing block header");
    const size = data.getUint32(pos, true);
    const packed = data.getUint32(pos + 4, true);
    pos += 8;
    if (!size && !packed) break;
    check(size && size <= CHUNK_MAX && packed && pos + packed <= delta.length,
      "Invalid block length");
    remaining -= size;
    check(remaining >= 0, "Delta exceeds inflation budget");
    const raw = yield { size, bytes: delta.subarray(pos, pos + packed) };
    pos += packed;
    check(raw.length === size, "Wrong inflated length");
    let i = 0;
    while (i < size) {
      if (used < 24) {
        check(dst < output.length, "Trailing record");
        const n = Math.min(24 - used, size - i);
        control.set(raw.subarray(i, i + n), used);
        used += n;
        i += n;
        if (used < 24) continue;
        diff = Number(fields.getBigInt64(0, true));
        extra = Number(fields.getBigInt64(8, true));
        seek = Number(fields.getBigInt64(16, true));
        check(diff >= 0 && extra >= 0 && diff + extra <= output.length - dst,
          "Invalid record length");
        // Only the initial seek into the base may consume no output.
        check(diff + extra > 0 || (dst === 0 && src === 0 && seek > 0),
          "Empty record");
        check(src + diff <= old.length && Number.isSafeInteger(seek) &&
          src + diff + seek >= 0 && src + diff + seek <= old.length,
          "Invalid base offset");
      }
      while (diff && i < size) {
        output[dst++] = raw[i++] + old[src++];
        diff--;
      }
      const n = Math.min(extra, size - i);
      output.set(raw.subarray(i, i + n), dst);
      dst += n;
      i += n;
      extra -= n;
      if (!diff && !extra) {
        src += seek;
        used = 0;
      }
    }
  }
  check(pos === delta.length && !used && dst === output.length, "Invalid delta end");
  return output;
}

async function inflate({ size, bytes }) {
  const reader = new Response(bytes).body.pipeThrough(
    new DecompressionStream("deflate-raw")).getReader();
  const raw = new Uint8Array(size);
  let offset = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) return raw.subarray(0, offset);
    if (offset + value.length > size) {
      reader.cancel().catch(() => {});
      throw new Error("Inflated block exceeds declared size");
    }
    raw.set(value, offset);
    offset += value.length;
  }
}

export async function applyWasmDelta(old, delta, { maxOutputBytes } = {}) {
  const header = parseDeltaHeader(delta);
  check(old.length === header.oldSize && await sha(old) === header.oldSha256, "Wrong base");
  const blocks = decodeBlocks(old, delta, header, maxOutputBytes);
  let step = blocks.next();
  while (!step.done) step = blocks.next(await inflate(step.value));
  check(await sha(step.value) === header.newSha256, "Wrong output SHA-256");
  return step.value;
}

async function download(url, stage, fetchImpl, signal, timeout, limit, onProgress) {
  const controller = new AbortController();
  let reader, timer, rejectAbort;
  const aborted = new Promise((_, reject) => { rejectAbort = reject; });
  function abort() {
    const reason = signal?.reason ?? new Error("Stalled download");
    rejectAbort(reason);
    controller.abort(reason);
    reader?.cancel().catch(() => {});
  }
  function reset() {
    clearTimeout(timer);
    if (timeout > 0) timer = setTimeout(abort, timeout);
  }
  signal?.throwIfAborted();
  signal?.addEventListener("abort", abort, { once: true });
  async function read() {
    reset();
    const response = await fetchImpl(url, { signal: controller.signal });
    if (controller.signal.aborted) {
      response.body?.cancel().catch(() => {});
      controller.signal.throwIfAborted();
    }
    if (response.status !== 200) {
      response.body?.cancel().catch(() => {});
      throw new Error("HTTP " + response.status);
    }
    const total = response.headers.has("content-encoding") ? 0 : Number(response.headers.get("content-length")) || 0;
    reader = response.body.getReader();
    const parts = [];
    let loaded = 0, last = 0, time = Date.now();
    for (;;) {
      const { done, value } = await reader.read();
      controller.signal.throwIfAborted();
      if (!done && value.length) {
        reset();
        loaded += value.length;
        check(loaded <= limit, "Download exceeds limit");
        parts.push(value);
      }
      if (done || loaded - last >= 32768 || Date.now() - time >= 200) {
        try { onProgress?.({ loaded, total, stage }); } catch {}
        time = Date.now();
        last = loaded;
      }
      if (done) break;
    }
    const bytes = new Uint8Array(loaded);
    let offset = 0;
    for (const part of parts) {
      bytes.set(part, offset);
      offset += part.length;
    }
    return bytes;
  }
  try {
    // Race once per request, so a long transfer retains no per-read listeners.
    const reading = read();
    reading.catch(() => {});
    return await Promise.race([aborted, reading]);
  } catch (error) {
    controller.abort();
    reader?.cancel().catch(() => {});
    throw error;
  } finally {
    clearTimeout(timer);
    signal?.removeEventListener("abort", abort);
  }
}

export async function fetchWasmWithDelta({
  url, expectedSha256, baseBytes, baseUrl, deltaUrl, fetchImpl = fetch, cache,
  cacheKey = url, stallTimeoutMs = DEFAULT_STALL_TIMEOUT_MS,
  maxOutputBytes = DEFAULT_MAX_OUTPUT, onProgress, signal,
}) {
  if (expectedSha256 !== undefined) {
    check(typeof expectedSha256 === "string" && /^[a-f0-9]{64}$/i.test(expectedSha256),
      "Expected a 64-digit hex SHA-256");
    check(globalThis.crypto?.subtle, "Web Crypto is required to verify SHA-256");
  }
  const expected = expectedSha256?.toLowerCase();
  async function finish(bytes, source, deltaBytes) {
    check(bytes.length > 0 && bytes.length <= maxOutputBytes, "Invalid WASM size");
    if (expected && source !== "delta") {
      check(await sha(bytes) === expected, "Wrong WASM SHA-256");
    }
    signal?.throwIfAborted();
    const response = new Response(bytes, { headers: { "Content-Type": "application/wasm" } });
    if (cache && source !== "cache") {
      Promise.resolve().then(() => cache.put(cacheKey, response.clone())).catch(() => {});
    }
    return { bytes, response, source, deltaBytes };
  }
  async function cached(key) {
    const hit = await cache?.match(key);
    if (hit?.status === 200) return new Uint8Array(await hit.arrayBuffer());
  }
  signal?.throwIfAborted();
  try {
    const hit = await cached(cacheKey);
    if (hit) return await finish(hit, "cache");
  } catch {}
  if (expected && deltaUrl && globalThis.DecompressionStream) {
    try {
      const old = baseBytes ?? (baseUrl && await cached(baseUrl));
      if (old) {
        const delta = await download(deltaUrl, "delta", fetchImpl, signal,
          stallTimeoutMs, 2 * maxOutputBytes + CHUNK_MAX, onProgress);
        check(parseDeltaHeader(delta).newSha256 === expected, "Unexpected delta target");
        const bytes = await applyWasmDelta(old, delta, { maxOutputBytes });
        return await finish(bytes, "delta", delta.length);
      }
    } catch {}
  }
  const bytes = await download(url, "full", fetchImpl, signal, 0, maxOutputBytes, onProgress);
  return finish(bytes, "full");
}
