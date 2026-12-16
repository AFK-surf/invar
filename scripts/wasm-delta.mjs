#!/usr/bin/env node
import { createHash, randomUUID } from "node:crypto";
import { mkdir, readFile, rename, rm, writeFile } from "node:fs/promises";
import { dirname, isAbsolute, join, relative, resolve, sep } from "node:path";
import { pathToFileURL } from "node:url";
import { parseArgs } from "node:util";
import { brotliCompressSync, deflateRawSync, inflateRawSync } from "node:zlib";
import { MAGIC, CHUNK_MAX, DEFAULT_MAX_OUTPUT, parseDeltaHeader, decodeBlocks, checkDeltaPath, targetDigest }
  from "../web/wasm-delta.mjs";

export { MAGIC, CHUNK_MAX, DEFAULT_MAX_OUTPUT, parseDeltaHeader };
const hash = bytes => createHash("sha256").update(bytes).digest("hex");

// SA-IS on integer symbols ending in a unique zero sentinel. Sort LMS
// substrings, recurse on their names, then induce all remaining suffixes.
function sais(text, alphabet) {
  const n = text.length;
  if (n === 1) return Int32Array.of(0);
  const small = new Uint8Array(n);
  small[n - 1] = 1;
  for (let i = n - 2; i >= 0; i--) {
    small[i] = text[i] === text[i + 1] ? small[i + 1] : text[i] < text[i + 1];
  }
  const lms = i => i > 0 && small[i] && !small[i - 1];
  const starts = new Int32Array(alphabet + 1);
  const rank = new Int32Array(n);
  let count = 0;
  for (let i = 0; i < n; i++) {
    starts[text[i] + 1]++;
    if (lms(i)) rank[i] = count++;
  }
  for (let i = 1; i <= alphabet; i++) starts[i] += starts[i - 1];
  const positions = new Int32Array(count);
  for (let i = 1; i < n; i++) if (lms(i)) positions[rank[i]] = i;
  const sa = new Int32Array(n);
  const cursor = new Int32Array(starts.length);
  function induce(order) {
    sa.fill(-1);
    cursor.set(starts);
    for (let i = count - 1; i >= 0; i--) {
      const p = positions[order ? order[i] : i];
      sa[--cursor[text[p] + 1]] = p;
    }
    cursor.set(starts);
    for (let i = 0; i < n; i++) {
      const p = sa[i] - 1;
      if (p >= 0 && !small[p]) sa[cursor[text[p]]++] = p;
    }
    cursor.set(starts);
    for (let i = n - 1; i >= 0; i--) {
      const p = sa[i] - 1;
      if (p >= 0 && small[p]) sa[--cursor[text[p] + 1]] = p;
    }
  }
  induce(null);
  const names = new Int32Array(count);
  let prev = -1, name = -1;
  for (const p of sa) {
    if (!lms(p)) continue;
    let same = prev >= 0;
    for (let k = 0; same; k++) {
      same = text[p + k] === text[prev + k] && small[p + k] === small[prev + k];
      if (k && (lms(p + k) || lms(prev + k))) {
        same &&= lms(p + k) === lms(prev + k);
        break;
      }
    }
    if (!same) name++;
    names[rank[p]] = name;
    prev = p;
  }
  if (name + 1 < count) induce(sais(names, name + 1));
  else {
    const order = new Int32Array(count);
    for (let i = 0; i < count; i++) order[names[i]] = i;
    induce(order);
  }
  return sa;
}

const prefix = (a, i) => (a[i] << 16) | (a[i + 1] << 8) | a[i + 2];

function suffixSearch(old, next) {
  const text = new Uint16Array(old.length + 1);
  for (let i = 0; i < old.length; i++) text[i] = old[i] + 1;
  const sa = sais(text, 257);
  // Three-byte buckets. Use a sparse directory for small files. Suffixes
  // shorter than three bytes can only precede other entries in their bucket.
  const sparse = old.length < 256 * 1024;
  const buckets = sparse ? new Map() : new Uint32Array((1 << 24) + 1);
  if (sparse) {
    for (let i = 1; i < sa.length; i++) {
      if (sa[i] + 3 > old.length) continue;
      const key = prefix(old, sa[i]);
      const range = buckets.get(key);
      if (range) range[1]++;
      else buckets.set(key, [i, i + 1]);
    }
  } else {
    buckets[0] = 1;
    for (let i = 0; i < old.length; i++) buckets[prefix(old, i) + 1]++;
    for (let i = 1; i < buckets.length; i++) buckets[i] += buckets[i - 1];
  }
  return i => {
    const key = prefix(next, i);
    let lo, hi;
    if (sparse) {
      const range = buckets.get(key);
      if (!range) return [0, 0];
      [lo, hi] = range;
    } else {
      lo = buckets[key];
      hi = buckets[key + 1];
      while (lo < hi && sa[lo] + 3 > old.length) lo++;
    }
    let best = 0, start = 0;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      const p = sa[mid];
      let len = 3;
      while (i + len < next.length && p + len < old.length && next[i + len] === old[p + len]) len++;
      if (len > best) { best = len; start = p; }
      if (i + len === next.length) break;
      if (p + len === old.length || old[p + len] < next[i + len]) lo = mid + 1;
      else hi = mid;
    }
    return [start, best];
  };
}

// Probe aligned base blocks at every target offset with a rolling polynomial.
// Always compare the actual bytes before extending a hit.
function sameBlocks(old, next) {
  const width = 256;
  const table = new Map();
  let power = 1;
  for (let j = 1; j < width; j++) power = Math.imul(power, 257);
  function key(a, pos) {
    let h = 0;
    for (let j = 0; j < width; j++) h = (Math.imul(h, 257) + a[pos + j]) | 0;
    return h;
  }
  for (let i = old.length - old.length % width - width; i >= 0; i -= width) table.set(key(old, i), i);
  const hits = [];
  let i = 0, h, covered = 0;
  while (i + width <= next.length && table.size) {
    h ??= key(next, i);
    const p = table.get(h);
    if (p !== undefined && old.subarray(p, p + width).equals(next.subarray(i, i + width))) {
      let len = width;
      while (i + len < next.length && p + len < old.length && next[i + len] === old[p + len]) len++;
      hits.push([i, p, len]);
      covered += len;
      i += len;
      h = undefined;
    } else {
      h = (Math.imul(h - Math.imul(next[i], power), 257) + next[i + width]) | 0;
      i++;
    }
  }
  return covered * 10 >= next.length * 9 ? hits : null;
}

function* matches(old, next) {
  const hits = sameBlocks(old, next);
  if (hits) {
    yield* hits;
  } else if (old.length >= 24 && next.length >= 24) {
    const search = suffixSearch(old, next);
    // A match must pay for its 24-byte record within the decoder budget.
    for (let i = 0; i + 24 <= next.length;) {
      const [p, len] = search(i);
      if (len < 24) i++;
      else {
        yield [i, p, len];
        i += len;
      }
    }
  }
}

export function makeDelta(oldBytes, newBytes, { name } = {}) {
  if (!newBytes.length || newBytes.length > DEFAULT_MAX_OUTPUT) throw new Error("Invalid output size");
  const old = Buffer.from(oldBytes.buffer, oldBytes.byteOffset, oldBytes.byteLength);
  const next = Buffer.from(newBytes.buffer, newBytes.byteOffset, newBytes.byteLength);
  let path;
  if (name !== undefined) {
    checkDeltaPath(name);
    path = Buffer.from(name);
    if (path.length > 65535 || path.toString() !== name) throw new Error("Invalid delta path");
  }
  const pos = 12 + (path ? 2 + path.length : 0);
  const header = Buffer.alloc(pos + 56);
  header.write(MAGIC);
  if (path) {
    header.writeUInt32LE(1, 8);
    header.writeUInt16LE(path.length, 12);
    path.copy(header, 14);
  }
  // n_inflate and n_deflate stay zero for uncompressed WASM inputs.
  header.writeBigUInt64LE(BigInt(old.length), pos + 4);
  header.write(hash(old), pos + 12, "hex");
  header.writeBigUInt64LE(BigInt(next.length), pos + 48);
  const parts = [header];
  const raw = Buffer.allocUnsafe(CHUNK_MAX);
  let used = 0;
  function flush() {
    if (!used) return;
    const packed = deflateRawSync(raw.subarray(0, used));
    const frame = Buffer.alloc(8);
    frame.writeUInt32LE(used);
    frame.writeUInt32LE(packed.length, 4);
    parts.push(frame, packed);
    used = 0;
  }
  function append(bytes) {
    for (let i = 0; i < bytes.length;) {
      const n = bytes.copy(raw, used, i);
      used += n;
      i += n;
      if (used === CHUNK_MAX) flush();
    }
  }
  // Extend each match over the gap up to the next anchor. Sparse changes
  // then compress as mostly zero differences without a record per change.
  let src = 0, dst = 0;
  function emit(end, seekTo) {
    const x = Math.min(end - dst, old.length - src);
    const y = end - dst - x;
    const control = Buffer.alloc(24);
    control.writeBigInt64LE(BigInt(x));
    control.writeBigInt64LE(BigInt(y), 8);
    control.writeBigInt64LE(BigInt(seekTo - src - x), 16);
    append(control);
    for (let j = 0; j < x; j++) {
      raw[used++] = next[dst + j] - old[src + j];
      if (used === CHUNK_MAX) flush();
    }
    append(next.subarray(dst + x, end));
    src = seekTo;
    dst = end;
  }
  for (const [i, p] of matches(old, next)) {
    if (p !== src + i - dst) emit(i, p);
  }
  emit(next.length, old.length);
  flush();
  parts.push(Buffer.alloc(8));
  return Buffer.concat(parts);
}

export function applyDeltaSync(old, delta, { expectedSha256, maxOutputBytes } = {}) {
  const expected = targetDigest(expectedSha256);
  const header = parseDeltaHeader(delta);
  if (old.length !== header.oldSize || hash(old) !== header.oldSha256) throw new Error("Wrong base");
  const blocks = decodeBlocks(old, delta, header, maxOutputBytes);
  let step = blocks.next();
  while (!step.done) {
    const { bytes, size } = step.value;
    const { buffer, engine } = inflateRawSync(bytes, { maxOutputLength: size, info: true });
    if (engine.bytesWritten !== bytes.length) throw new Error("Trailing compressed bytes");
    step = blocks.next(buffer);
  }
  if (hash(step.value) !== expected) throw new Error("Wrong output SHA-256");
  return Buffer.from(step.value.buffer);
}

export function createLocalStore(rootDir) {
  const root = resolve(rootDir);
  function path(key) {
    const file = resolve(root, key);
    const rel = relative(root, file);
    if (!rel || rel === ".." || rel.startsWith(".." + sep) || isAbsolute(rel)) {
      throw new Error("Invalid store key");
    }
    return file;
  }
  return {
    async get(key) {
      try { return await readFile(path(key)); }
      catch (error) {
        if (error.code !== "ENOENT") throw error;
        return null;
      }
    },
    async put(key, bytes) {
      const file = path(key);
      await mkdir(dirname(file), { recursive: true });
      const temp = file + "." + randomUUID() + ".tmp";
      try {
        await writeFile(temp, bytes, { flag: "wx" });
        await rename(temp, file);
      } finally {
        await rm(temp, { force: true });
      }
    },
  };
}

export function updateBaseList(prev, current, maxBases, pin) {
  if (!Number.isInteger(maxBases) || maxBases < 1) throw new Error("Invalid base count");
  const list = [...new Set([current, ...prev])].slice(0, maxBases);
  if (pin && maxBases > 1 && !list.includes(pin)) list[Math.min(list.length, maxBases - 1)] = pin;
  return list;
}

// Each target has an independent history. Publish content before its index.
// The time budget is cooperative: finish the current operation before stopping.
export async function generateWebDeltas({
  dir, targets, store, maxBases = 10, keepBelow = 0.8, deadlineMs = Infinity,
  dryRun = false, log = console.log, warn = console.warn,
}) {
  if (!Number.isSafeInteger(maxBases) || maxBases < 1) throw new Error("Invalid --bases");
  if (!Number.isFinite(keepBelow) || keepBelow < 0 || keepBelow > 1) {
    throw new Error("Invalid --keep-below");
  }
  const end = performance.now() + deadlineMs;
  const generated = [];
  for (const { file, name } of targets) {
    if (performance.now() >= end) break;
    try {
      const next = await readFile(join(dir, file));
      const current = hash(next);
      const index = name + "/bases.json";
      const baseKey = id => name + "/" + id + ".wasm";
      const saved = await store.get(index);
      const history = saved ? JSON.parse(Buffer.from(saved).toString()) : [];
      if (!Array.isArray(history) ||
          !history.every(id => typeof id === "string" && /^[a-f0-9]{64}$/i.test(id))) {
        throw new Error("Invalid " + index);
      }
      const bases = updateBaseList(history, current, maxBases);
      if (!dryRun && JSON.stringify(history) !== JSON.stringify(bases)) {
        if (history[0] !== current) await store.put(baseKey(current), next);
        await store.put(index, JSON.stringify(bases) + "\n");
      }
      let full;
      for (const id of history.slice(0, maxBases)) {
        if (performance.now() >= end) return generated;
        if (id.toLowerCase() === current) continue;
        const key = name + "/" + id + "-" + current + ".delta";
        try {
          if (await store.get(key)) { log("Exists " + key); continue; }
          const old = await store.get(baseKey(id));
          if (!old || hash(old) !== id.toLowerCase()) { warn("Missing or invalid base " + id); continue; }
          full ??= brotliCompressSync(next).length;
          if (performance.now() >= end) return generated;
          const delta = makeDelta(old, next, { name: file });
          if (delta.length > keepBelow * full) { log("Skipped " + key); continue; }
          if (!dryRun) await store.put(key, delta);
          generated.push(key);
          log(key + " " + delta.length + " bytes vs " + full + " Brotli");
        } catch (error) { warn(key, error); }
      }
    } catch (error) { warn(file, error); }
  }
  return generated;
}

async function main([action, ...args]) {
  const options = Object.fromEntries(
    ["old", "new", "out", "name", "expected-sha256", "delta", "dir", "targets", "store", "bases", "keep-below"]
      .map(key => [key, { type: "string" }]));
  options["dry-run"] = { type: "boolean" };
  const { values: v, positionals } = parseArgs({ args, options, allowPositionals: true });
  switch (action) {
    case "make":
      return writeFile(v.out, makeDelta(await readFile(v.old), await readFile(v.new), { name: v.name }));
    case "apply":
      return writeFile(v.out, applyDeltaSync(await readFile(v.old), await readFile(v.delta),
        { expectedSha256: v["expected-sha256"] }));
    case "info":
      return console.log(JSON.stringify(parseDeltaHeader(await readFile(positionals[0]))));
    case "batch":
      return generateWebDeltas({
        dir: v.dir, targets: v.targets.split(",").map(file => ({ file, name: file })),
        store: createLocalStore(v.store), maxBases: Number(v.bases ?? 10),
        keepBelow: Number(v["keep-below"]?.trim() === "" ? NaN : v["keep-below"] ?? 0.8), dryRun: v["dry-run"],
      });
    default:
      throw new Error("Expected make, apply, info or batch");
  }
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  await main(process.argv.slice(2));
}
