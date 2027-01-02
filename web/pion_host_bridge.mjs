// Zero-copy bridge between Pion wasm32 (`packages/host_web`) and `web/host.js` (`globalThis.__mbhost`).
// Attaches `mb_web_*` imports onto `rt.imports.pion_rt` and routes `H.run` callbacks + browser events
// (modifier state, keyup, async clipboard, picker, downloads, keep-awake, drag-and-drop, native views,
// WebCodecs/WebAudio streams, terminal, streaming HTTP, WebSocket, WebAuthn, Pointer Lock, Gamepads, a11y, perf recording) to Wasm.

const INST = 64;
const KEYMAP = {
  Backspace: 1, Delete: 2, ArrowLeft: 3, ArrowRight: 4, ArrowUp: 5, ArrowDown: 6,
  Enter: 7, Home: 8, End: 9, PageUp: 15, PageDown: 16, Escape: 17, Tab: 18,
};
const MOD_KEYS = new Set(["Shift", "Control", "Alt", "Meta", "OS"]);

function b64urlToU8(s) {
  const pad = s.length % 4 ? "=".repeat(4 - (s.length % 4)) : "";
  const bin = atob(s.replace(/-/g, "+").replace(/_/g, "/") + pad);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

function u8ToB64url(buf) {
  const u8 = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
  let bin = "";
  for (let i = 0; i < u8.length; i++) bin += String.fromCharCode(u8[i]);
  return btoa(bin).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}

export function unescapeSemField(s) {
  if (!s || s.indexOf("\\") === -1) return s || "";
  let out = "";
  for (let i = 0; i < s.length; i++) {
    const ch = s[i];
    if (ch === "\\" && i + 1 < s.length) {
      const nxt = s[i + 1];
      if (nxt === "\\") { out += "\\"; i++; continue; }
      if (nxt === "n") { out += "\n"; i++; continue; }
      if (nxt === "r") { out += "\r"; i++; continue; }
      if (nxt === "u" && s.slice(i + 2, i + 6).toLowerCase() === "001f") {
        out += "\x1f";
        i += 5;
        continue;
      }
    }
    out += ch;
  }
  return out;
}

export function a11yRoleSpec(role) {
  switch (role) {
    case "Text": return { tag: "span", role: null };
    case "Group": return { tag: "div", role: "group" };
    case "Button": return { tag: "button", role: null };
    case "Link": return { tag: "div", role: "link" };
    case "Checkbox": return { tag: "div", role: "checkbox" };
    case "Switch":
    case "Toggle": return { tag: "div", role: "switch" };
    case "Radio": return { tag: "div", role: "radio" };
    case "RadioGroup": return { tag: "div", role: "radiogroup" };
    case "Slider": return { tag: "div", role: "slider" };
    case "ProgressBar": return { tag: "div", role: "progressbar" };
    case "Meter": return { tag: "div", role: "meter" };
    case "Tab": return { tag: "div", role: "tab" };
    case "TabList": return { tag: "div", role: "tablist" };
    case "TabPanel": return { tag: "div", role: "tabpanel" };
    case "Dialog": return { tag: "div", role: "dialog" };
    case "AlertDialog": return { tag: "div", role: "alertdialog" };
    case "Tooltip": return { tag: "div", role: "tooltip" };
    case "Menu": return { tag: "div", role: "menu" };
    case "MenuBar": return { tag: "div", role: "menubar" };
    case "MenuItem": return { tag: "div", role: "menuitem" };
    case "MenuItemCheckbox": return { tag: "div", role: "menuitemcheckbox" };
    case "MenuItemRadio": return { tag: "div", role: "menuitemradio" };
    case "Listbox": return { tag: "div", role: "listbox" };
    case "Option": return { tag: "div", role: "option" };
    case "Combobox": return { tag: "div", role: "combobox" };
    case "Toolbar": return { tag: "div", role: "toolbar" };
    case "Separator": return { tag: "div", role: "separator" };
    case "Image": return { tag: "div", role: "img" };
    case "TextField":
    case "SearchField": return { tag: "div", role: "textbox" };
    case "Status": return { tag: "div", role: "status" };
    case "Region": return { tag: "div", role: "region" };
    case "Navigation": return { tag: "nav", role: "navigation" };
    case "Form": return { tag: "div", role: "form" };
    case "Heading": return { tag: "div", role: "heading" };
    case "ScrollArea": return { tag: "div", role: "region" };
    case "Table": return { tag: "div", role: "table" };
    case "Row": return { tag: "div", role: "row" };
    case "ColumnHeader": return { tag: "div", role: "columnheader" };
    case "Cell": return { tag: "div", role: "cell" };
    case "List": return { tag: "div", role: "list" };
    case "ListItem": return { tag: "div", role: "listitem" };
    case "Alert": return { tag: "div", role: "alert" };
    case "Timer": return { tag: "div", role: "timer" };
    case "Tree": return { tag: "div", role: "tree" };
    case "TreeItem": return { tag: "div", role: "treeitem" };
    case "Grid": return { tag: "div", role: "grid" };
    case "GridCell": return { tag: "div", role: "gridcell" };
    case "RowHeader": return { tag: "div", role: "rowheader" };
    default: return { tag: "span", role: null };
  }
}

// What a field, a list or a heading says beside its state (the head of ui's a11y.pion: the flags i r o b n x y, l and k
// with their numbers), as ARIA's attributes, on its node of the mirror and on the page's own field while that stands for
// it; one not said is taken off.
function a11yMorePut(el, flags) {
  const on = (f) => (flags.includes(f) ? "true" : null);
  const [, level = null] = /l(\d+)/.exec(flags) || [];
  const [, at = null, of = null] = /k(\d+)\/(\d+)/.exec(flags) || [];
  const said = {
    "aria-invalid": on("i"),
    "aria-required": on("r"),
    "aria-readonly": on("o"),
    "aria-busy": on("b"),
    "aria-multiselectable": on("n"),
    "aria-orientation": flags.includes("y") ? "vertical" : flags.includes("x") ? "horizontal" : null,
    "aria-level": level,
    "aria-posinset": at,
    "aria-setsize": of === "0" ? "-1" : of, // (how many is not known: ARIA's -1)
  };
  for (const name in said) {
    if (said[name] !== null) el.setAttribute(name, said[name]);
    else el.removeAttribute(name);
  }
}

// The processor never calls into Wasm. In isolated pages each end owns one
// cursor (one spare frame distinguishes full from empty). Else every packet
// stays charged to the producer until its last frame has been consumed.
const audioOutSource = `
class AudioOutProcessor extends AudioWorkletProcessor {
  constructor({processorOptions: {shared}}) {
    super();
    if (shared) {
      this.cursor = new Int32Array(shared, 0, 2);
      this.ring = new Float32Array(shared, 8);
    } else {
      this.blocks = [];
      this.offset = 0;
      this.port.onmessage = ({data}) => this.blocks.push(data);
    }
  }
  process(_, outputs) {
    const left = outputs[0][0], right = outputs[0][1];
    let i = 0;
    if (this.cursor) {
      let read = Atomics.load(this.cursor, 0);
      const write = Atomics.load(this.cursor, 1);
      while (read !== write && i < left.length) {
        left[i] = this.ring[read++];
        right[i++] = this.ring[read++];
        if (read === this.ring.length) read = 0;
      }
      Atomics.store(this.cursor, 0, read);
    } else {
      while (this.blocks.length && i < left.length) {
        const block = this.blocks[0];
        while (this.offset < block.length && i < left.length) {
          left[i] = block.samples[this.offset++];
          right[i++] = block.samples[this.offset++];
        }
        if (this.offset === block.length) {
          this.offset = 0;
          this.blocks.shift();
          this.port.postMessage(block, [block.samples.buffer]);
        }
      }
    }
    left.fill(0, i);
    right.fill(0, i);
    return true;
  }
}
registerProcessor("invar-audio-out", AudioOutProcessor);`;

function audioOutSupported() {
  return typeof AudioContext === "function" && "audioWorklet" in AudioContext.prototype
    && typeof AudioWorkletNode === "function" && typeof Blob === "function"
    && typeof URL?.createObjectURL === "function";
}

function openAudioOut(rate, capacity) {
  let ctx, node, url, cursor, ring;
  const pool = [];
  let pending = 0;
  const revoke = () => {
    if (url) URL.revokeObjectURL(url);
    url = null;
  };
  const resume = () => {
    if (ctx && ctx.state !== "running") ctx.resume().catch(() => {
      if (ctx?.state === "closed") close();
    });
  };
  const close = () => {
    if (!ctx) return;
    globalThis.removeEventListener?.("pointerup", resume, true);
    globalThis.removeEventListener?.("keydown", resume, true);
    revoke();
    if (node) {
      node.onprocessorerror = node.port.onmessage = null;
      node.port.close();
      node.disconnect();
    }
    if (ctx.state !== "closed") ctx.close().catch(() => {});
    ctx = node = ring = cursor = null;
    pending = pool.length = 0;
  };
  try {
    ctx = new AudioContext({ sampleRate: rate, latencyHint: "interactive" });
    if (ctx.sampleRate !== rate) {
      close();
      return null;
    }
    if (globalThis.crossOriginIsolated && typeof SharedArrayBuffer === "function") {
      const shared = new SharedArrayBuffer(8 + (capacity + 1) * 8);
      cursor = new Int32Array(shared, 0, 2);
      ring = new Float32Array(shared, 8);
    } else {
      const size = Math.min(1024, capacity);
      for (let i = 0; i < Math.max(8, Math.ceil(capacity / size)); i++) {
        pool.push({ samples: new Float32Array(size * 2), length: 0 });
      }
    }
    globalThis.addEventListener?.("pointerup", resume, true);
    globalThis.addEventListener?.("keydown", resume, true);
    url = URL.createObjectURL(new Blob([audioOutSource], { type: "text/javascript" }));
    ctx.audioWorklet.addModule(url).then(() => {
      revoke();
      if (!ctx) return;
      node = new AudioWorkletNode(ctx, "invar-audio-out", {
        numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2],
        processorOptions: { shared: ring?.buffer },
      });
      node.onprocessorerror = close;
      if (!ring) node.port.onmessage = ({data}) => {
        if (!ctx) return;
        pending -= data.length / 2;
        pool.push(data);
      };
      node.connect(ctx.destination);
    }).catch(close);
  } catch {
    close();
    return null;
  }
  const queued = () => cursor
    ? (Atomics.load(cursor, 1) - Atomics.load(cursor, 0) + ring.length) % ring.length / 2
    : pending;
  return {
    close, resume, queued,
    state: () => !ctx || ctx.state === "closed" ? 3 : !node ? 0 : ctx.state === "running" ? 2 : 1,
    write(src) {
      if (!node || ctx.state === "closed") return 0;
      const n = Math.min(src.length, (capacity - queued()) * 2);
      if (ring) {
        let write = Atomics.load(cursor, 1);
        for (let i = 0; i < n; i++) {
          ring[write++] = src[i];
          if (write === ring.length) write = 0;
        }
        Atomics.store(cursor, 1, write);
        return n / 2;
      }
      let i = 0;
      while (i < n && pool.length) {
        const block = pool.pop();
        block.length = Math.min(n - i, block.samples.length);
        for (let j = 0; j < block.length; j++) block.samples[j] = src[i++];
        pending += block.length / 2;
        node.port.postMessage(block, [block.samples.buffer]);
      }
      return i / 2;
    },
  };
}

export function attachHostBridge(rt, perfHooks = {}) {
  const host = () => globalThis.__mbhost;
  // ---- fail-stop: an instance that threw runs nothing again ----
  // Whatever is thrown out of a call into the instance (a trap, `WebAssembly.RuntimeError`; a Pion panic or halt, an
  // `Error` its runtime throws; anything else) left it part way through what it was doing: none of its state can be
  // trusted again, not only what the throw was about. Every call into it from here (a frame, an input, a message, a
  // timer's wake, an answer to what it asked of the host: clipboard, fetch, decode, …) goes through `wasm()`, so the
  // first throw ends it: the host's frames and waits stop (host.js H.stop), every later call returns at once without
  // entering it, answers still on their way are dropped where they arrive, and the page is told once
  // (`console.error` with the error and its stack; `invar:fatal` on `window`, its `detail.error` the error). Nothing
  // reloads it.
  // Hot-path query caches & HANG log throttle state (reset on markStopped).
  let keysPlatformNav = null;
  let keysPlatformVal = null;
  let bridgeFontScaleVal = null;
  let bridgeFontScaleDpr = null;
  let bridgeFontScaleRoot = null;
  const bridgeFontScaleUnsubs = [];
  const invalidateBridgeFontScale = () => { bridgeFontScaleVal = null; };
  const clearBridgeFontScale = () => {
    for (const off of bridgeFontScaleUnsubs) { try { off(); } catch {} }
    bridgeFontScaleUnsubs.length = 0;
    bridgeFontScaleVal = null;
    bridgeFontScaleDpr = null;
    bridgeFontScaleRoot = null;
  };
  const armBridgeFontScale = (root) => {
    if (bridgeFontScaleRoot === root) return bridgeFontScaleUnsubs.length > 0;
    clearBridgeFontScale();
    bridgeFontScaleRoot = root;
    if (typeof window !== "undefined" && typeof window.addEventListener === "function") {
      window.addEventListener("resize", invalidateBridgeFontScale, { passive: true });
      bridgeFontScaleUnsubs.push(() => { try { window.removeEventListener("resize", invalidateBridgeFontScale); } catch {} });
      const vv = window.visualViewport;
      if (vv && typeof vv.addEventListener === "function") {
        vv.addEventListener("resize", invalidateBridgeFontScale, { passive: true });
        bridgeFontScaleUnsubs.push(() => { try { vv.removeEventListener("resize", invalidateBridgeFontScale); } catch {} });
      }
    }
    if (typeof MutationObserver === "function" && root) {
      try {
        const mo = new MutationObserver(invalidateBridgeFontScale);
        mo.observe(root, { attributes: true, attributeFilter: ["style", "class"] });
        bridgeFontScaleUnsubs.push(() => { try { mo.disconnect(); } catch {} });
      } catch {}
    }
    if (typeof document !== "undefined" && document.fonts && typeof document.fonts.addEventListener === "function") {
      document.fonts.addEventListener("loadingdone", invalidateBridgeFontScale);
      bridgeFontScaleUnsubs.push(() => { try { document.fonts.removeEventListener("loadingdone", invalidateBridgeFontScale); } catch {} });
    }
    return bridgeFontScaleUnsubs.length > 0;
  };
  const HANG_LOG_MIN_INTERVAL_MS = 1000;
  let lastHangLogMs = -Infinity;
  let hangSuppressed = 0;

  let dead = null;
  let depth = 0;
  let renderWakeDepth = 0;
  const guarded = new WeakMap();
  const markStopped = (error) => {
    if (!dead) dead = { error: error || new Error("host stopped") };
    closeAudioOutputs();
    try { clearClipImagePending(); } catch {}
    try { clearBridgeFontScale(); } catch {}
    lastHangLogMs = -Infinity;
    hangSuppressed = 0;
  };
  const die = (error) => {
    if (dead) return;
    markStopped(error);
    try { console.error("invar: the app stopped: its Wasm instance threw, and nothing runs in it again", error); } catch {}
    try { const H = host(); if (H && H.stop) H.stop(); } catch {}
    try {
      if (typeof window !== "undefined" && typeof window.dispatchEvent === "function" && typeof CustomEvent === "function") {
        window.dispatchEvent(new CustomEvent("invar:fatal", { detail: { error }, cancelable: true }));
      }
    } catch {}
  };
  // `fn` run as a call into the instance: undefined, not run, once it is dead; a throw ends it. One thrown in a call
  // made while another is under way (an import calling back in) is thrown on, out through the instance's frames
  // below it, and the outermost call returns undefined.
  const enter = (fn, self, args) => {
    const H = host();
    if (dead || (H && typeof H.stopped === "function" && H.stopped())) {
      if (!dead) markStopped(new Error("host stopped"));
      return undefined;
    }
    depth++;
    try {
      return fn.apply(self, args);
    } catch (e) {
      die(e);
      if (depth > 1) throw e;
      return undefined;
    } finally {
      depth--;
    }
  };
  // The instance's exports, each function a call through `enter`; null once it is dead.
  const wasm = () => {
    const H = host();
    if (dead || (H && typeof H.stopped === "function" && H.stopped())) return null;
    const raw = rt.getExports();
    if (!raw || typeof raw !== "object") return raw;
    let g = guarded.get(raw);
    if (!g) {
      g = {};
      for (const k of Object.keys(raw)) {
        const v = raw[k];
        g[k] = typeof v === "function" ? (...a) => enter(v, raw, a) : v;
      }
      guarded.set(raw, g);
    }
    return g;
  };
  // A media query's `matches` as the host keeps its MediaQueryList (host.js H.mediaMatches: made once, read live);
  // without the host, a list made once here and kept. False where media queries cannot be asked.
  const bridgeMediaLists = new Map();
  const mediaMatches = (q) => {
    const H = host();
    if (H && H.mediaMatches) return H.mediaMatches(q);
    if (typeof matchMedia !== "function") return false;
    let mq = bridgeMediaLists.get(q);
    if (!mq) {
      mq = matchMedia(q);
      bridgeMediaLists.set(q, mq);
    }
    return !!mq.matches;
  };
  let secretCopied = null;
  let secretSeq = 0;
  let secretClearPending = false;
  let secretRetryArmed = false;
  let clipWriteAttempt = 0;
  let clipWriteSeq = 0;
  let clipSettledSeq = 0;
  const clipInFlight = new Set();
  const clipImagePending = new Map();
  let nextBridgeClipImageReq = 0;
  const clearClipImagePending = () => {
    if (!clipImagePending.size) return;
    const entries = Array.from(clipImagePending.values());
    clipImagePending.clear();
    for (const entry of entries) {
      if (entry.kind === "direct") {
        entry.cancelled = true;
        if (!entry.blobSettled) {
          entry.blobSettled = true;
          entry.rejectBlob(new Error("stopped"));
        }
      }
      entry.settle(false, false);
    }
  };
  const hasNewerClipInFlight = (seq) => {
    for (const s of clipInFlight) {
      if (s > seq) return true;
    }
    return false;
  };
  const armSecretRetryOnFocus = () => {
    if (secretRetryArmed || typeof window === "undefined" || !window.addEventListener) return;
    secretRetryArmed = true;
    window.addEventListener(
      "focus",
      () => {
        secretRetryArmed = false;
        if (secretClearPending) bridge.mb_web_clipboard_secret_off();
      },
      { once: true },
    );
  };
  const finishClipWrite = (seq, ok, onOk) => {
    clipInFlight.delete(seq);
    if (ok && seq >= clipSettledSeq) {
      clipSettledSeq = seq;
      onOk();
    } else if (!ok && secretClearPending && secretSeq > 0 && clipSettledSeq === secretSeq && !hasNewerClipInFlight(secretSeq)) {
      bridge.mb_web_clipboard_secret_off();
    }
  };
  const f64View = (ptr, count) => {
    const mem = rt.getMemory();
    const p = Number(ptr);
    if (!mem || !p || count <= 0) return new Float64Array(0);
    return new Float64Array(mem.buffer, p, count);
  };
  const f32View = (ptr, count) => {
    const mem = rt.getMemory();
    const p = Number(ptr);
    if (!mem || !p || count <= 0) return new Float32Array(0);
    return new Float32Array(mem.buffer, p, count);
  };
  const u8Slice = (ptr, len) => {
    const mem = rt.getMemory();
    const p = Number(ptr), n = Number(len);
    if (!mem || !p || n <= 0) return new Uint8Array(0);
    return new Uint8Array(mem.buffer, p, n).slice();
  };

  let lastBytesLen = 0;
  const allocRawBytes = (src) => {
    const u8 = src instanceof Uint8Array ? src : new Uint8Array(src || 0);
    lastBytesLen = u8.length;
    if (!u8.length) return 0n;
    const ptr = rt.imports.pion_rt.pion_ptr_alloc(BigInt(u8.length));
    const mem = rt.getMemory();
    new Uint8Array(mem.buffer, Number(ptr), u8.length).set(u8);
    return ptr;
  };

  let firstFrameReported = false;
  const frameTimes = [];
  let modsHeld = 0;
  let desktopListenersAttached = false;
  const keyUpEvents = [];

  // Pointer lock delta accumulator
  let pointerDx = 0;
  let pointerDy = 0;

  // In-memory performance log recorder
  let perfRecording = false;
  const perfLines = [];
  let perfBytes = 0;

  // Accessibility live DOM mirror (lazily created on first tree sync)
  let a11yEl = null;
  const a11yNodes = new Map();
  const a11yKeyPassthrough = new WeakSet();
  let a11ySyncingFocus = false;
  let lastA11yFocusId = "0";
  // The roles whose value a browser reads out of aria-valuetext (WAI-ARIA: those with a range).
  const A11Y_RANGE_ROLES = new Set(["meter", "progressbar", "scrollbar", "slider", "spinbutton"]);
  const A11Y_GEOM_DEBOUNCE_MS = 250;
  const A11Y_GEOM_MAX_WAIT_MS = 1000;
  const a11yNow = () =>
    typeof performance !== "undefined" && typeof performance.now === "function"
      ? performance.now()
      : Date.now();
  const pendingA11yGeom = new Set();
  let a11yGeomTimer = null;
  let a11yGeomFirstAt = null;
  let a11yGeomDueAt = 0;

  function ensureA11yRoot() {
    if (a11yEl && a11yEl.isConnected) return a11yEl;
    if (typeof document === "undefined" || !document.body) return null;
    a11yEl = document.getElementById("a11y") || document.createElement("div");
    a11yEl.id = "a11y";
    a11yEl.setAttribute("role", "application");
    a11yEl.setAttribute("aria-label", "Invar Application");
    a11yEl.style.cssText = "position:fixed;inset:0;pointer-events:none;overflow:hidden;opacity:0;z-index:1;contain:strict;";
    if (!a11yEl.isConnected) document.body.appendChild(a11yEl);
    return a11yEl;
  }

  function deliverA11yAction(payload) {
    const json = JSON.stringify(payload);
    const H = host();
    if (H && H.post) {
      H.post("a11y", json);
    }
    if (H && H.requestFrame) H.requestFrame();
  }

  function activateA11yNode(id) {
    const cur = a11yNodes.get(id);
    if (!cur || cur.flags.includes("d")) return;
    deliverA11yAction({ op: "press", action: "activate", id: Number(id) });
  }

  function cancelA11yGeomTimer() {
    if (a11yGeomTimer !== null) {
      clearTimeout(a11yGeomTimer);
      a11yGeomTimer = null;
    }
    a11yGeomFirstAt = null;
    a11yGeomDueAt = 0;
  }

  function applyA11yGeometry(el, node) {
    const last = node._last;
    const hasKids = !!(node.kids && node.kids.length > 0);
    if (
      last &&
      last.appliedEl === el &&
      last.x === node.x &&
      last.y === node.y &&
      last.w === node.w &&
      last.h === node.h &&
      last.geomHasKids === hasKids
    ) {
      return;
    }
    // contain:layout style establishes a stacking context and isolates layout/style
    // without clipping overflow (avoiding contain:paint), preventing full-subtree
    // PrePaint/Paint invalidation when an ancestor moves.
    // Leaf nodes clip their own text so narrow controls do not wrap and expand
    // their accessibility bounding box over neighboring controls; containers
    // keep overflow visible so out-of-bounds child mirror nodes remain unclipped.
    const leafClip = hasKids ? "" : "overflow:hidden;white-space:nowrap;box-sizing:border-box;";
    el.style.cssText =
      `position:absolute;left:${node.x}px;top:${node.y}px;width:${node.w}px;height:${node.h}px;` +
      "margin:0;padding:0;border:0;background:transparent;pointer-events:none;contain:layout style;" +
      leafClip;
    if (last) {
      last.x = node.x;
      last.y = node.y;
      last.w = node.w;
      last.h = node.h;
      last.geomHasKids = hasKids;
      last.appliedEl = el;
    }
  }

  // Children are positioned relative to their DOM parent with position:absolute,
  // so moving a node moves its whole subtree without rewriting descendants.
  function applyA11yGeometryNow(node) {
    if (!node) return;
    pendingA11yGeom.delete(node.id);
    if (node.el) applyA11yGeometry(node.el, node);
    if (pendingA11yGeom.size === 0) cancelA11yGeomTimer();
  }

  function flushA11yGeom() {
    a11yGeomTimer = null;
    a11yGeomFirstAt = null;
    a11yGeomDueAt = 0;
    if (!pendingA11yGeom.size) return;
    const ids = Array.from(pendingA11yGeom);
    pendingA11yGeom.clear();
    for (let i = 0; i < ids.length; i++) {
      const n = a11yNodes.get(ids[i]);
      if (n && n.el) applyA11yGeometry(n.el, n);
    }
  }

  function scheduleA11yGeom(id) {
    pendingA11yGeom.add(id);
    const now = a11yNow();
    if (a11yGeomFirstAt === null || now < a11yGeomFirstAt) {
      a11yGeomFirstAt = now;
    }
    const remain = Math.max(0, A11Y_GEOM_MAX_WAIT_MS - (now - a11yGeomFirstAt));
    const delay = Math.min(A11Y_GEOM_DEBOUNCE_MS, remain);
    const targetAt = now + delay;
    if (a11yGeomTimer !== null) {
      if (targetAt === a11yGeomDueAt || a11yGeomDueAt <= now) return;
      clearTimeout(a11yGeomTimer);
    }
    a11yGeomDueAt = targetAt;
    a11yGeomTimer = setTimeout(flushA11yGeom, delay);
  }

  function syncA11yElement(node, root) {
    if (node.id === "0") return false;
    const spec = a11yRoleSpec(node.role);
    let el = node.el;
    let created = false;
    if (!el || el.tagName.toLowerCase() !== spec.tag) {
      if (el && el.parentNode) el.parentNode.removeChild(el);
      el = document.createElement(spec.tag);
      if (spec.tag === "button") el.type = "button";
      el.id = "invar-a11y-" + node.id;
      el.dataset.a11yId = node.id;
      const nid = node.id;
      // An activatable mirror element handles its own activation and stops the
      // event, so a nested control (Tab inside TabList) never also activates its
      // ancestors; a click on a part that does not activate (a Text inside a
      // Button) goes on to the element that does.
      el.addEventListener("click", (e) => {
        const cur = a11yNodes.get(nid);
        if (!cur || cur.flags.includes("d")) {
          e.preventDefault();
          e.stopPropagation();
          return;
        }
        if (!cur.actions.includes("a")) return;
        e.preventDefault();
        e.stopPropagation();
        activateA11yNode(nid);
      });
      el.addEventListener("focus", () => {
        if (a11ySyncingFocus) return;
        const cur = a11yNodes.get(nid);
        if (!cur || cur.flags.includes("d")) return;
        deliverA11yAction({ op: "focus", action: "focus", id: Number(nid) });
      });
      el.addEventListener("keydown", (e) => {
        if (a11yKeyPassthrough.has(e)) return;
        // The app's own focus is on this node: the key is the app's, as on every other host (which way an arrow goes
        // right to left, what a modifier makes of it, whether Enter is this control's at all). The window's listener
        // tells the app (host.js setupInput). Taken here only on an element the app's focus is not on.
        if (nid === lastA11yFocusId) {
          a11yKeyPassthrough.add(e);
          return;
        }
        const cur = a11yNodes.get(nid);
        if (!cur || cur.flags.includes("d")) {
          if (cur && (e.key === "Enter" || e.key === " ")) {
            e.preventDefault();
            e.stopPropagation();
          }
          return;
        }
        // Editable controls (TextField, SearchField, editable Combobox) and Combobox triggers
        // let Enter / Space pass through to the host key pipeline without synthesizing a11y
        // `activate` or triggering pressable a11y ancestors (Selector commits active option on
        // Enter and editable fields type Space).
        if (
          cur.actions.includes("t") ||
          cur.role === "TextField" ||
          cur.role === "SearchField" ||
          cur.role === "Combobox"
        ) {
          if (e.key === "Enter" || e.key === " ") {
            a11yKeyPassthrough.add(e);
          }
          return;
        }
        if ((e.key === "ArrowUp" || e.key === "ArrowRight") && cur.actions.includes("i")) {
          e.preventDefault();
          e.stopPropagation();
          deliverA11yAction({ op: "inc", action: "increment", id: Number(nid) });
          return;
        }
        if ((e.key === "ArrowDown" || e.key === "ArrowLeft") && cur.actions.includes("d")) {
          e.preventDefault();
          e.stopPropagation();
          deliverA11yAction({ op: "dec", action: "decrement", id: Number(nid) });
          return;
        }
        // Handled here for every tag, <button> included: left to the browser,
        // the key would also reach the ancestors' listeners first.
        // WAI-ARIA links activate on Enter only; Space is left alone.
        const activatesOnKey = e.key === "Enter" || (e.key === " " && cur.role !== "Link");
        if (activatesOnKey && (cur.actions.includes("a") || spec.tag === "button")) {
          e.preventDefault();
          e.stopPropagation();
          activateA11yNode(nid);
        } else if ((e.key === "Enter" || e.key === " ") && e.target === el) {
          // A control that does not activate on this key (e.g. Slider, or Space on a Link)
          // keeps it from bubbling to a pressable ancestor while leaving default behavior intact.
          e.stopPropagation();
        }
      });
      if (spec.tag === "button") {
        // Space activated it on keydown already: no click synthesized on keyup.
        el.addEventListener("keyup", (e) => {
          if (e.key === " ") {
            e.preventDefault();
            e.stopPropagation();
          }
        });
      }
      if (node.el && node.el !== el) {
        // The old element's children move into the new one (in kids order below).
        for (const k of node.kids || []) {
          const c = a11yNodes.get(k);
          if (c && c.el) el.appendChild(c.el);
        }
      }
      node.el = el;
      root.appendChild(el);
      created = true;
    }

    const last = created ? null : node._last;
    let semanticChanged = created;

    if (!last || last.role !== spec.role) {
      if (spec.role) el.setAttribute("role", spec.role);
      else el.removeAttribute("role");
      semanticChanged = true;
    }

    const isGenericText = node.role === "Text" || (spec.tag === "span" && spec.role === null);
    const isValueTextRole =
      node.role === "Combobox" || node.role === "TextField" || node.role === "SearchField";
    const hasKids = !!(node.kids && node.kids.length > 0);
    const label = node.label || node.value || node.description || "";
    const textContent = isValueTextRole ? (node.value || "") : label;
    if (
      !last ||
      last.label !== label ||
      last.textContent !== textContent ||
      last.isGenericText !== isGenericText ||
      last.hasKids !== hasKids
    ) {
      if (!isGenericText && label) el.setAttribute("aria-label", label);
      else el.removeAttribute("aria-label");
      if (!hasKids) {
        if (el.textContent !== textContent) el.textContent = textContent;
      } else {
        // What holds others: a text's own words stand in front of them (a button laid over
        // words, a link in them); any other's are its aria-label alone.
        const own = isGenericText ? textContent : "";
        let words = el.firstChild;
        if (!words || words.nodeType !== 3) {
          words = own ? el.insertBefore(document.createTextNode(""), words) : null;
        }
        if (words && words.data !== own) words.data = own;
      }
      semanticChanged = true;
    }

    // A browser reads aria-valuetext only on a role with a range: another role's value is said first in its description.
    const isRangeRole = !!node.hasRange || A11Y_RANGE_ROLES.has(spec.role);
    const description = [isValueTextRole || isRangeRole ? "" : node.value, node.description]
      .filter((said, i, all) => said && said !== label && all.indexOf(said) === i)
      .join(", ");
    if (!last || last.description !== description) {
      if (description) el.setAttribute("aria-description", description);
      else el.removeAttribute("aria-description");
      semanticChanged = true;
    }

    const flags = node.flags;
    // (as its role changes too: which attribute says it is chosen goes by it)
    if (!last || last.flags !== flags || last.role !== spec.role) {
      // Two-letter state flags: lowercase = has the state, uppercase = it is on
      // ("c" / "cC" / "cM", "e" / "eE", "p" / "pP"). Check the uppercase first.
      const chosen = flags.includes("s") ? "true" : flags.includes("u") ? "false" : null;
      // (a radio is checked, never selected: ARIA has no aria-selected for one, and reads one that says neither unchecked)
      const chosenIsChecked = spec.role === "radio" || spec.role === "menuitemradio";
      if (flags.includes("C")) el.setAttribute("aria-checked", "true");
      else if (flags.includes("M")) el.setAttribute("aria-checked", "mixed");
      else if (flags.includes("c")) el.setAttribute("aria-checked", "false");
      else if (chosenIsChecked && chosen) el.setAttribute("aria-checked", chosen);
      else el.removeAttribute("aria-checked");

      if (flags.includes("E")) el.setAttribute("aria-expanded", "true");
      else if (flags.includes("e")) el.setAttribute("aria-expanded", "false");
      else el.removeAttribute("aria-expanded");

      if (chosen && !chosenIsChecked) el.setAttribute("aria-selected", chosen);
      else el.removeAttribute("aria-selected");

      if (flags.includes("P")) el.setAttribute("aria-pressed", "true");
      else if (flags.includes("p")) el.setAttribute("aria-pressed", "false");
      else el.removeAttribute("aria-pressed");

      const disabled = flags.includes("d");
      // (said, never the element's own `disabled`: a browser takes the focus from a <button> as that is set, where the
      // app leaves it on a control that turns itself off)
      if (disabled) el.setAttribute("aria-disabled", "true");
      else el.removeAttribute("aria-disabled");
      a11yMorePut(el, flags);
      semanticChanged = true;
    }

    if (!last || last.controls !== node.controls) {
      if (node.controls && node.controls !== "0") el.setAttribute("aria-controls", "invar-a11y-" + node.controls);
      else el.removeAttribute("aria-controls");
      semanticChanged = true;
    }

    if (!last || last.roleDescription !== node.roleDescription) {
      if (node.roleDescription) el.setAttribute("aria-roledescription", node.roleDescription);
      else el.removeAttribute("aria-roledescription");
      semanticChanged = true;
    }

    if (!last || last.current !== node.current) {
      if (node.current) el.setAttribute("aria-current", node.current);
      else el.removeAttribute("aria-current");
      semanticChanged = true;
    }

    if (!last || last.haspopup !== node.haspopup) {
      if (node.haspopup) el.setAttribute("aria-haspopup", node.haspopup);
      else el.removeAttribute("aria-haspopup");
      semanticChanged = true;
    }

    if (!last || last.activeDescendant !== node.activeDescendant) {
      if (node.activeDescendant && node.activeDescendant !== "0") {
        el.setAttribute("aria-activedescendant", "invar-a11y-" + node.activeDescendant);
      } else {
        el.removeAttribute("aria-activedescendant");
      }
      semanticChanged = true;
    }

    const valueText = isRangeRole && !isValueTextRole ? node.value || "" : "";
    if (!last || last.valueText !== valueText) {
      if (valueText) el.setAttribute("aria-valuetext", valueText);
      else el.removeAttribute("aria-valuetext");
      semanticChanged = true;
    }

    if (
      !last ||
      last.hasRange !== node.hasRange ||
      last.rangeLow !== node.rangeLow ||
      last.rangeAt !== node.rangeAt ||
      last.rangeHigh !== node.rangeHigh
    ) {
      if (node.hasRange) {
        el.setAttribute("aria-valuemin", node.rangeLow);
        el.setAttribute("aria-valuenow", node.rangeAt);
        el.setAttribute("aria-valuemax", node.rangeHigh);
      } else {
        el.removeAttribute("aria-valuemin");
        el.removeAttribute("aria-valuenow");
        el.removeAttribute("aria-valuemax");
      }
      semanticChanged = true;
    }

    const disabled = flags.includes("d");
    const focusable =
      (node.actions.includes("a") ||
        node.actions.includes("i") ||
        node.actions.includes("d") ||
        node.actions.includes("f")) &&
      !disabled;
    if (!last || last.actions !== node.actions || last.disabled !== disabled) {
      if (focusable && el !== a11yImeHiddenEl) el.tabIndex = 0;
      else if (el === a11yImeHiddenEl) el.tabIndex = -1;
      // (off: no stop of Tab's, and still able to keep a focus it has, which no tabindex at all would take from it)
      else if (disabled) el.tabIndex = -1;
      else el.removeAttribute("tabindex");
      semanticChanged = true;
    }

    const geomChanged =
      !last ||
      last.appliedEl !== el ||
      last.x !== node.x ||
      last.y !== node.y ||
      last.w !== node.w ||
      last.h !== node.h ||
      last.geomHasKids !== hasKids;

    node._last = {
      role: spec.role,
      label,
      textContent,
      description,
      isGenericText,
      hasKids,
      valueText,
      hasRange: node.hasRange,
      rangeLow: node.rangeLow,
      rangeAt: node.rangeAt,
      rangeHigh: node.rangeHigh,
      flags,
      controls: node.controls,
      activeDescendant: node.activeDescendant,
      roleDescription: node.roleDescription,
      current: node.current,
      haspopup: node.haspopup,
      actions: node.actions,
      disabled,
      x: last ? last.x : node.x,
      y: last ? last.y : node.y,
      w: last ? last.w : node.w,
      h: last ? last.h : node.h,
      geomHasKids: last ? last.geomHasKids : null,
      appliedEl: last ? last.appliedEl : null,
    };

    if (geomChanged) {
      if (semanticChanged) {
        applyA11yGeometryNow(node);
      } else {
        scheduleA11yGeom(node.id);
      }
    }
    return semanticChanged;
  }

  let a11yImeHiddenEl = null;
  const a11yImeBound = new WeakSet();

  function clearImeA11yAttrs(el) {
    if (!el) return;
    el.removeAttribute("role");
    el.removeAttribute("aria-label");
    el.removeAttribute("aria-description");
    el.removeAttribute("aria-expanded");
    el.removeAttribute("aria-controls");
    el.removeAttribute("aria-activedescendant");
    el.removeAttribute("aria-disabled");
    a11yMorePut(el, "");
  }

  function bindImeA11yListeners(el) {
    if (!el || a11yImeBound.has(el) || typeof el.addEventListener !== "function") return;
    a11yImeBound.add(el);
    const resync = () => syncA11yImeHost(lastA11yFocusId);
    el.addEventListener("focus", resync);
    el.addEventListener("blur", resync);
  }

  function restoreHiddenA11yMirror(el) {
    if (!el) return;
    el.removeAttribute("aria-hidden");
    const nid = el.dataset && el.dataset.a11yId;
    const node = nid ? a11yNodes.get(nid) : null;
    if (node) {
      const disabled = node.flags.includes("d");
      const focusable =
        (node.actions.includes("a") ||
          node.actions.includes("i") ||
          node.actions.includes("d") ||
          node.actions.includes("f")) &&
        !disabled;
      if (focusable) el.tabIndex = 0;
      else el.removeAttribute("tabindex");
    }
  }

  function syncA11yImeHost(focusId) {
    if (typeof document === "undefined" || typeof document.getElementById !== "function") return;
    const imeTa = document.getElementById("ime");
    const imePw = document.getElementById("ime-pw");
    bindImeA11yListeners(imeTa);
    bindImeA11yListeners(imePw);
    const ae = document.activeElement;
    const activeIme = ae && (ae === imeTa || ae === imePw) ? ae : null;
    if (imeTa !== activeIme) clearImeA11yAttrs(imeTa);
    if (imePw !== activeIme) clearImeA11yAttrs(imePw);

    const foc = focusId && focusId !== "0" ? a11yNodes.get(focusId) : null;
    const isEditable = !!(
      foc &&
      (foc.actions.includes("t") || foc.role === "TextField" || foc.role === "SearchField")
    );
    if (!isEditable || !activeIme) {
      clearImeA11yAttrs(activeIme);
      if (a11yImeHiddenEl) {
        restoreHiddenA11yMirror(a11yImeHiddenEl);
        a11yImeHiddenEl = null;
      }
      return;
    }

    const label = foc.label || foc.value || foc.description || "";
    if (label) activeIme.setAttribute("aria-label", label);
    else activeIme.removeAttribute("aria-label");
    const desc = foc.description && label !== foc.description ? foc.description : "";
    if (desc) activeIme.setAttribute("aria-description", desc);
    else activeIme.removeAttribute("aria-description");
    if (foc.flags.includes("d")) activeIme.setAttribute("aria-disabled", "true");
    else activeIme.removeAttribute("aria-disabled");
    a11yMorePut(activeIme, foc.flags);
    if (foc.role === "Combobox") {
      activeIme.setAttribute("role", "combobox");
      if (foc.flags.includes("E")) activeIme.setAttribute("aria-expanded", "true");
      else if (foc.flags.includes("e")) activeIme.setAttribute("aria-expanded", "false");
      else activeIme.removeAttribute("aria-expanded");
      if (foc.controls && foc.controls !== "0") {
        activeIme.setAttribute("aria-controls", "invar-a11y-" + foc.controls);
      } else {
        activeIme.removeAttribute("aria-controls");
      }
      if (foc.activeDescendant && foc.activeDescendant !== "0") {
        activeIme.setAttribute("aria-activedescendant", "invar-a11y-" + foc.activeDescendant);
      } else {
        activeIme.removeAttribute("aria-activedescendant");
      }
    } else {
      activeIme.removeAttribute("role");
      activeIme.removeAttribute("aria-expanded");
      activeIme.removeAttribute("aria-controls");
      activeIme.removeAttribute("aria-activedescendant");
    }

    // While the focused host IME element carries the live semantics, hide the duplicate mirror
    // node in `#a11y` and take it out of Tab order so assistive tech sees exactly one control.
    const wantHidden = foc.el || null;
    if (a11yImeHiddenEl && a11yImeHiddenEl !== wantHidden) {
      restoreHiddenA11yMirror(a11yImeHiddenEl);
    }
    if (wantHidden) {
      wantHidden.setAttribute("aria-hidden", "true");
      wantHidden.tabIndex = -1;
    }
    a11yImeHiddenEl = wantHidden;
  }

  function applyA11yTree(wire) {
    const root = ensureA11yRoot();
    if (!root || !wire) return;
    const lines = wire.split("\n");
    let full = false;
    let focusId = "0";
    const batch = [];
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      if (!line) continue;
      const parts = line.split("\x1f");
      if (parts[0] === "T") {
        full = parts[1] === "1";
        focusId = parts[2] || "0";
      } else if (parts[0] === "N" && parts.length >= 17) {
        const kidsRaw = parts[16] || "";
        const kids = kidsRaw ? kidsRaw.split(",").filter(Boolean) : [];
        const hasRange = !!(parts[12] && parts[12].length > 0);
        batch.push({
          id: parts[1],
          parent: "0",
          role: parts[2] || "",
          flags: parts[3] || "",
          x: Number(parts[4]) || 0,
          y: Number(parts[5]) || 0,
          w: Number(parts[6]) || 0,
          h: Number(parts[7]) || 0,
          label: unescapeSemField(parts[8] || ""),
          value: unescapeSemField(parts[9] || ""),
          description: unescapeSemField(parts[10] || ""),
          hasRange,
          rangeLow: parts[11] || "",
          rangeAt: parts[12] || "",
          rangeHigh: parts[13] || "",
          actions: parts[14] || "",
          widget: Number(parts[15]) || 0,
          kids,
          controls: parts.length > 17 ? (parts[17] || "") : "",
          activeDescendant: parts.length > 18 ? (parts[18] || "") : "",
          roleDescription: parts.length > 20 ? unescapeSemField(parts[20] || "") : "",
          current: parts.length > 21 ? (parts[21] || "") : "",
          haspopup: parts.length > 22 ? (parts[22] || "") : "",
        });
      }
    }

    let structuralChanged = full;
    const kidsChangedIds = new Set();
    if (full) {
      cancelA11yGeomTimer();
      pendingA11yGeom.clear();
      for (const n of a11yNodes.values()) {
        if (n.el && n.el.parentNode) n.el.parentNode.removeChild(n.el);
      }
      a11yNodes.clear();
    }

    const held = new Set();
    for (let i = 0; i < batch.length; i++) {
      for (const k of batch[i].kids) held.add(k);
    }

    const letGo = [];
    for (let i = 0; i < batch.length; i++) {
      const n = batch[i];
      const prev = a11yNodes.get(n.id);
      if (prev) {
        n.parent = prev.parent || "0";
        const nextKids = new Set(n.kids);
        for (const k of prev.kids) {
          if (!nextKids.has(k)) letGo.push(k);
        }
        if (prev.kids.length !== n.kids.length || prev.kids.some((k, idx) => k !== n.kids[idx])) {
          structuralChanged = true;
          kidsChangedIds.add(n.id);
        }
        n.el = prev.el || null;
        n._last = prev._last || null;
      } else {
        n.el = null;
        n._last = null;
        structuralChanged = true;
        kidsChangedIds.add(n.id);
      }
      a11yNodes.set(n.id, n);
    }

    const reparented = [];
    for (let i = 0; i < batch.length; i++) {
      const n = batch[i];
      for (const k of n.kids) {
        const c = a11yNodes.get(k);
        if (c && c.parent !== n.id) {
          c.parent = n.id;
          if (!full) reparented.push(k);
        }
      }
    }

    for (let i = 0; i < letGo.length; i++) {
      const k = letGo[i];
      if (held.has(k)) continue;
      const gone = a11yNodes.get(k);
      if (gone) {
        if (gone.el && gone.el.parentNode) gone.el.parentNode.removeChild(gone.el);
        a11yNodes.delete(k);
        pendingA11yGeom.delete(k);
        structuralChanged = true;
        for (const c of gone.kids) letGo.push(c);
      }
    }
    if (pendingA11yGeom.size === 0) cancelA11yGeomTimer();

    let anySemanticOrStruct = structuralChanged;
    // Parents whose children must be mounted again: nodes whose kids changed
    // (or that are new), and around every element made anew (a role whose tag
    // changed), which starts out under the root.
    const remount = new Set();
    for (let i = 0; i < batch.length; i++) {
      const n = batch[i];
      const hadEl = n.el;
      if (syncA11yElement(n, root)) {
        anySemanticOrStruct = true;
      }
      if (kidsChangedIds.has(n.id)) remount.add(n.id);
      if (n.el && n.el !== hadEl) {
        remount.add(n.id);
        remount.add(n.parent || "0");
      }
    }

    // Mount children under their real semantic parent DOM element in kids order
    for (const pid of remount) {
      const p = a11yNodes.get(pid);
      const parentEl = pid === "0" ? root : p && p.el;
      if (!p || !parentEl || !p.kids.length) continue;
      // Keep DOM (reading) order equal to the semantic kids order, also when
      // existing children are only reordered.
      // The child that has the browser's focus, or holds it, stays where it is and the others go round it: moved, it
      // would lose the focus (to the page's body), though the app's is where it was.
      let keep = document.activeElement;
      while (keep && keep.parentNode !== parentEl) keep = keep.parentNode;
      let pos = 0;
      for (const k of p.kids) {
        const c = a11yNodes.get(k);
        if (!c || !c.el || c.el === parentEl) continue;
        const at = parentEl.children[pos] || null;
        if (at !== c.el && c.el === keep) {
          // (those before it that come after it now: to the end, each put in its place as it is come to)
          for (let n = parentEl.children.length - pos; n > 0 && parentEl.children[pos] !== keep; n--) {
            parentEl.appendChild(parentEl.children[pos]);
          }
        } else if (at !== c.el) {
          parentEl.insertBefore(c.el, at);
        }
        pos++;
      }
    }

    if (reparented.length) {
      for (let i = 0; i < reparented.length; i++) {
        const c = a11yNodes.get(reparented[i]);
        if (c) {
          pendingA11yGeom.delete(c.id);
          if (c.el) applyA11yGeometry(c.el, c);
        }
      }
      if (pendingA11yGeom.size === 0) cancelA11yGeomTimer();
    }

    if (anySemanticOrStruct) {
      root.dataset.treeLen = String(wire.length);
    }

    if (focusId && focusId !== "0") {
      const ae = document.activeElement;
      const inA11y = !!(ae && root.contains(ae));
      const isNeutralHost =
        !ae || ae === document.body || ae === document.documentElement || ae.id === "c";
      if (inA11y || (focusId !== lastA11yFocusId && isNeutralHost)) {
        const target = a11yNodes.get(focusId)?.el;
        if (target && target !== ae && typeof target.focus === "function") {
          a11ySyncingFocus = true;
          try {
            target.focus({ preventScroll: true });
          } finally {
            a11ySyncingFocus = false;
          }
        }
      }
    } else if (lastA11yFocusId !== "0") {
      // The app's focus let go of (a press on something else): the browser's with it, or the next key would still be
      // that control's.
      const el = a11yNodes.get(lastA11yFocusId)?.el;
      if (el && el === document.activeElement) el.blur();
    }
    lastA11yFocusId = focusId;
    syncA11yImeHost(focusId);
  }

  // WebAuthn / Passkeys async request table
  let waNextId = 1;
  const waSlots = new Map();

  // Streaming HTTP (hostapi's zz_invar_http.pion): one fetch per wire id (hostapi's, new at each open), read from its
  // ReadableStream as it arrives, each step posted on the "http" channel ({"id","t":"meta"|"chunk"|"end"|"error"}, a
  // chunk's bytes beside it). Not EventSource: any method, request body and header (Authorization, Last-Event-ID) can
  // stream this way.
  const httpReqs = new Map();
  // flags bit 0 (1): opt-in cross-origin credentials ("include") with fail-closed redirect: "error";
  // 0 defaults to "same-origin" with default browser redirect handling.
  function httpOpen(id, method, url, headersJson, body, flags = 0) {
    const doFetch = globalThis.fetch;
    if (typeof doFetch !== "function" || typeof AbortController === "undefined") return 0;
    if (id <= 0 || httpReqs.has(id) || !method || !url) return -1;
    if (flags !== 0 && flags !== 1) return -1;
    // (no prototype: a "__proto__" header name is a header, not the object's prototype)
    const headers = Object.create(null);
    if (headersJson) {
      let o;
      try {
        o = JSON.parse(headersJson);
      } catch {
        return -1;
      }
      if (!o || typeof o !== "object" || Array.isArray(o)) return -1;
      for (const k of Object.keys(o)) headers[k] = String(o[k]);
    }
    const req = { ac: new AbortController(), live: true };
    httpReqs.set(id, req);
    const say = (msg, bytes) => {
      if (!req.live) return;
      const H = host();
      if (H && H.post) H.post("http", JSON.stringify(msg), bytes);
    };
    const done = () => {
      req.live = false;
      if (httpReqs.get(id) === req) httpReqs.delete(id);
    };
    const withCredentials = (flags & 1) !== 0;
    const init = {
      method,
      headers,
      signal: req.ac.signal,
      cache: "no-store",
      credentials: withCredentials ? "include" : "same-origin",
    };
    if (withCredentials) init.redirect = "error";
    const m = method.toUpperCase();
    if (body.length > 0 && m !== "GET" && m !== "HEAD") init.body = body;
    (async () => {
      try {
        const res = await doFetch(url, init);
        const hs = Object.create(null);
        res.headers.forEach((v, k) => { hs[k] = v; });
        say({ id, t: "meta", status: res.status, headers: hs });
        if (res.body && typeof res.body.getReader === "function") {
          const reader = res.body.getReader();
          req.reader = reader;
          for (;;) {
            const { done: end, value } = await reader.read();
            if (end || !req.live) break;
            if (value && value.length) say({ id, t: "chunk" }, value);
          }
        } else {
          const all = new Uint8Array(await res.arrayBuffer());
          if (all.length) say({ id, t: "chunk" }, all);
        }
        say({ id, t: "end" });
      } catch (err) {
        say({ id, t: "error", message: String(err && err.message ? err.message : err) });
      } finally {
        done();
      }
    })();
    return 1;
  }
  function httpCancel(id) {
    const req = httpReqs.get(id);
    if (!req) return;
    req.live = false;
    httpReqs.delete(id);
    try {
      req.ac.abort();
    } catch {}
    // (the body's reader let go now, not only once the abort reaches it)
    if (req.reader) req.reader.cancel().catch(() => {});
  }

  // Browser WebSockets (hostapi's zz_invar_ws.pion), keyed by the wire id of each open.
  const wsSockets = new Map();
  // Preserve a leading U+FEFF as part of the application's text.
  const wsTextDecoder = new TextDecoder("utf-8", { ignoreBOM: true });
  function wsPost(msg, bytes) {
    const H = host();
    if (H && H.post) H.post("ws", JSON.stringify(msg), bytes);
  }
  function wsForget(id, ws) {
    wsSockets.delete(id);
    ws.onopen = ws.onmessage = ws.onclose = ws.onerror = null;
  }
  function wsOpen(id, url, protocols) {
    if (id <= 0 || wsSockets.has(id) || !/^wss?:\/\//i.test(url)) return -1;
    if (typeof WebSocket === "undefined") return 0;
    let ws;
    try {
      const offered = protocols ? protocols.split(",").map((p) => p.trim()) : [];
      ws = new WebSocket(url, offered);
    } catch {
      return -1;
    }
    ws.binaryType = "arraybuffer";
    wsSockets.set(id, ws);
    ws.onopen = () => wsPost({ id, t: "open" });
    ws.onmessage = ({ data }) => {
      if (typeof data === "string") wsPost({ id, t: "text", text: data });
      else wsPost({ id, t: "binary" }, new Uint8Array(data));
    };
    ws.onclose = ({ code, reason }) => {
      wsForget(id, ws);
      wsPost({ id, t: "close", code, reason });
    };
    ws.onerror = () => {
      wsForget(id, ws);
      wsPost({ id, t: "error", message: "WebSocket connection failed" });
    };
    return 1;
  }
  function wsSend(id, data) {
    const ws = wsSockets.get(id);
    if (!ws || ws.readyState !== WebSocket.OPEN) return -1;
    try {
      ws.send(data);
      return 1;
    } catch {
      return -1;
    }
  }
  function wsClose(id, code, reason) {
    const ws = wsSockets.get(id);
    if (!ws) return;
    wsForget(id, ws);
    try {
      ws.close(code, reason);
    } catch {
      // Invalid close metadata still needs to release the browser connection.
      ws.close();
    }
  }

  // WebAudio PCM playback per stream id
  const audioOutputs = new Map();
  function canOpenAudioOut() {
    const H = host();
    // null marks a terminal host; standalone bridges have no registry.
    return !dead && H?.audioOutStops !== null && !H?.stopped?.() && audioOutSupported();
  }
  function closeAudioOutputs() {
    for (const output of audioOutputs.values()) output.close();
    audioOutputs.clear();
    host()?.audioOutStops?.delete(closeAudioOutputs);
  }
  let nextAudioOutput = 1;
  const audioStreams = new Map();
  function getAudioStream(id) {
    let s = audioStreams.get(id);
    if (!s) {
      s = { ctx: null, gain: null, nextTime: 0, playedSec: 0, queuedSec: 0, volume: 1.0 };
      audioStreams.set(id, s);
    }
    return s;
  }

  const state = {
    lastCursor: 0,
    lastClipboardText: "",
    lastTitle: "",
    keepAwake: false,
    lastIme: null,
    dark: false,
    badge: 0,
  };

  const modsFromEvent = (e) =>
    (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0);

  const keyCodeOf = (e) => {
    if (KEYMAP[e.key]) return KEYMAP[e.key];
    if (MOD_KEYS.has(e.key)) return 0;
    if (e.key && e.key.length === 1) return 1000 + e.key.toLowerCase().charCodeAt(0);
    return 0;
  };

  function triggerDownload(name, data, mime = "application/octet-stream") {
    if (typeof document === "undefined" || typeof Blob === "undefined" || typeof URL === "undefined") return false;
    try {
      const blob = new Blob([data], { type: mime || "application/octet-stream" });
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url;
      a.download = name || "download";
      a.style.display = "none";
      document.body.appendChild(a);
      a.click();
      setTimeout(() => {
        try { a.remove(); } catch {}
        try { URL.revokeObjectURL(url); } catch {}
      }, 1000);
      return true;
    } catch {
      return false;
    }
  }

  const isMacBrowser = typeof navigator !== "undefined" && /Mac|iPhone|iPad|iPod/i.test(navigator.platform || navigator.userAgent || "");
  const nonModExcludedKeys = new Set(["Shift", "Control", "Alt", "Meta", "OS", "AltGraph", "CapsLock", "NumLock", "ScrollLock", "Fn", "FnLock"]);
  const nonModExcludedCodes = new Set(["ShiftLeft", "ShiftRight", "ControlLeft", "ControlRight", "AltLeft", "AltRight", "MetaLeft", "MetaRight", "OSLeft", "OSRight", "CapsLock", "NumLock", "ScrollLock", "Fn"]);
  const nonModKeys = new Map();
  let nonModKeyDownSeq = 0;

  function attachDesktopListeners() {
    if (desktopListenersAttached || typeof window === "undefined") return;
    desktopListenersAttached = true;

    window.addEventListener("keydown", (e) => {
      modsHeld = modsFromEvent(e);
      if ((e.key === "Meta" || e.key === "OS") && isMacBrowser) {
        for (const entry of nonModKeys.values()) entry.meta = true;
      } else if (!nonModExcludedKeys.has(e.key) && !nonModExcludedCodes.has(e.code)) {
        const pk = e.code || e.key;
        if (pk) {
          nonModKeys.set(pk, { meta: !!e.metaKey });
          nonModKeyDownSeq = (nonModKeyDownSeq + 1) & 0x7fffffff;
        }
      }
    }, true);

    window.addEventListener("keyup", (e) => {
      modsHeld = modsFromEvent(e);
      if (e.key === "Meta" || e.key === "OS") {
        if (isMacBrowser) {
          for (const [pk, entry] of nonModKeys) {
            if (entry.meta) nonModKeys.delete(pk);
          }
        }
      } else {
        const pk = e.code || e.key;
        if (pk) nonModKeys.delete(pk);
      }
      if (e.isComposing || e.keyCode === 229) return;
      const code = keyCodeOf(e);
      keyUpEvents.push({ code, mods: modsHeld, key: e.key });
      if (keyUpEvents.length > 64) keyUpEvents.shift();
      // Legacy web-only trampoline (`host_web::set_key_up_handler`); cross-platform `ui::on_key_up`
      // uses `host.js`'s paired `OUTSIDE_KEY_UP = 19` channel via `web_outside` (no double delivery).
      const exp = wasm();
      if (exp && exp.web_key_up) {
        exp.web_key_up(code | 0, modsHeld | 0);
        const H = host();
        if (H && H.requestFrame) H.requestFrame();
      }
    }, true);

    window.addEventListener("mousemove", (e) => {
      if (typeof document !== "undefined" && document.pointerLockElement) {
        pointerDx += e.movementX || 0;
        pointerDy += e.movementY || 0;
      }
    }, true);

    window.addEventListener("blur", () => {
      modsHeld = 0;
      nonModKeys.clear();
    });
    if (typeof document !== "undefined") {
      document.addEventListener("visibilitychange", () => {
        if (document.hidden) {
          modsHeld = 0;
          nonModKeys.clear();
        }
      });
    }

    // Files dragged in from outside and let go on a window: web/host.js's own input (setupInput), said on
    // `invar.drop` with a pick of their reading, as the desktop hosts say them (packages/ui/src/drop.pion).
  }

  const shareStreams = new Map();
  let nextShareId = 0;
  const canShareFile = () =>
    typeof navigator !== "undefined" && typeof navigator.share === "function" &&
    typeof File !== "undefined" && navigator.userActivation?.isActive !== false;
  const sendShare = (payload, name) => {
    try {
      Promise.resolve(navigator.share(payload)).catch((err) => {
        if (err && err.name === "AbortError") return;
        const H = host();
        if (H && H.post) {
          H.post(
            "system",
            JSON.stringify({
              share_failed: { name: name || "", reason: (err && err.name) || "error" },
            })
          );
        }
      });
      return 1;
    } catch {
      return 0;
    }
  };

  const bridge = {
    // Keep the original methods for callers using this bridge directly and
    // for older Wasm. The typed calls in host_web/src/control.pion pass only
    // scalars. Forward exactly the original arguments without packing them.
    mb_web_dispatch_query(op, a, b) {
      switch (op) {
        case 0: return bridge.mb_web_last_bytes_len();
        case 1: return bridge.mb_web_non_mod_keys_held();
        case 2: return bridge.mb_web_non_mod_key_down_seq();
        case 3: return bridge.mb_web_full_screen();
        case 4: return bridge.mb_web_set_color_gamut(a);
        case 5: return bridge.mb_web_surface_gamut();
        case 6: return bridge.mb_web_a11y_on();
        case 7: return bridge.mb_web_drive(a);
        case 8: return bridge.mb_web_glyphs_ahead_able();
        case 9: return bridge.mb_web_atlas_size(a);
        case 10: return bridge.mb_web_atlas_generation();
        case 11: return bridge.mb_web_atlas_pages_most(a);
        case 12: return bridge.mb_web_atlas_pages_now(a);
        case 13: return bridge.mb_web_atlas_pages(a, b);
        case 14: return bridge.mb_web_atlas_initial_size(a);
        case 15: return bridge.mb_web_groups_here();
        case 16: return bridge.mb_web_layer_supported();
        case 17: return bridge.mb_web_layer_ready(a);
        case 18: return bridge.mb_web_layer_read_rgba_async(a);
        case 19: return bridge.mb_web_gpu3d_caps();
        case 20: return bridge.mb_web_gpu3d_pipeline_status(a);
        case 21: return bridge.mb_web_gpu3d_last_error();
        case 22: return bridge.mb_web_mic_start(a);
        case 23: return bridge.mb_web_tilt_start();
        case 24: return bridge.mb_web_midi_start();
        case 25: return bridge.mb_web_clipboard_image_begin(a);
        case 26: return bridge.mb_web_bench_mode();
        case 27: return bridge.mb_web_system_dark();
        case 28: return bridge.mb_web_reduce_transparency();
        case 29: return bridge.mb_web_keys_platform();
        case 30: return bridge.mb_web_pointer_kinds();
        case 31: return bridge.mb_web_hover_kinds();
        case 32: return bridge.mb_web_set_outside();
        case 33: return bridge.mb_web_cl_read();
        case 34: return bridge.mb_web_cl_state(a);
        case 35: return bridge.mb_web_cl_picture(a);
        case 36: return bridge.mb_web_cl_files(a);
        case 37: return bridge.mb_web_pk_start(a);
        case 38: return bridge.mb_web_pk_state(a);
        case 39: return bridge.mb_web_pk_count(a);
        case 40: return bridge.mb_web_kp_state(a);
        case 41: return bridge.mb_web_sh_finish(a);
        case 42: return bridge.mb_web_wa_able();
        case 43: return bridge.mb_web_post_take();
        case 44: return bridge.mb_web_nt_state(a);
        case 45: return bridge.mb_web_st_open();
        case 46: return bridge.mb_web_st_h264_here();
        case 47: return bridge.mb_web_st_h265_here();
        case 48: return bridge.mb_web_st_av1_here();
        case 49: return bridge.mb_web_st_feeds();
        case 50: return a === 1 ? (canOpenAudioOut() ? 2 : 0) : bridge.mb_web_st_audio_here();
        case 51: return bridge.mb_web_st_layers();
        case 52: return bridge.mb_web_tm_open(a, b);
        case 53: return bridge.mb_web_tm_modes(a);
        case 54: return bridge.mb_web_ncall_state(a);
        case 55: return bridge.mb_web_pointer_locked();
        case 56: return bridge.mb_web_pdf_pages(a);
        case 57: return bridge.mb_web_frames_dropped();
        case 58: return bridge.mb_web_perf_open(a);
        default: throw new RangeError(`mb_web_dispatch_query: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_command(op, a, b) {
      switch (op) {
        case 0: return bridge.mb_web_wheel_kept(a);
        case 1: return bridge.mb_web_set_dark(a);
        case 2: return bridge.mb_web_set_badge(a);
        case 3: return bridge.mb_web_set_full_screen(a);
        case 4: return bridge.mb_web_over_done(a);
        case 5: return bridge.mb_web_face_clear(a);
        case 6: return bridge.mb_web_face_set_ligatures(a, b);
        case 7: return bridge.mb_web_face_set_fallback(a, b);
        case 8: return bridge.mb_web_group_drop(a);
        case 9: return bridge.mb_web_layer_destroy(a);
        case 10: return bridge.mb_web_layer_read_rgba_cancel(a);
        case 11: return bridge.mb_web_shader_destroy(a);
        case 12: return bridge.mb_web_gpu3d_texture_destroy(a);
        case 13: return bridge.mb_web_gpu3d_buffer_destroy(a);
        case 14: return bridge.mb_web_gpu3d_sampler_destroy(a);
        case 15: return bridge.mb_web_gpu3d_batch_group_set(a);
        case 16: return bridge.mb_web_gpu3d_pipeline_destroy(a);
        case 17: return bridge.mb_web_gpu3d_reset();
        case 18: return bridge.mb_web_mic_stop();
        case 19: return bridge.mb_web_tilt_stop();
        case 20: return bridge.mb_web_midi_stop();
        case 21: return bridge.mb_web_midi_close(a);
        case 22: return bridge.mb_web_clipboard_image_cancel(a);
        case 23: return bridge.mb_web_clipboard_secret_off();
        case 24: return bridge.mb_web_exit(a);
        case 25: return bridge.mb_web_set_cursor(a);
        case 26: return bridge.mb_web_set_back();
        case 27: return bridge.mb_web_back_enabled(a);
        case 28: return bridge.mb_web_back_enabled_for(a, b);
        case 29: return bridge.mb_web_set_app_state();
        case 30: return bridge.mb_web_cl_end(a);
        case 31: return bridge.mb_web_pk_end(a);
        case 32: return bridge.mb_web_set_drop_inline_limit(a);
        case 33: return bridge.mb_web_kp_end(a);
        case 34: return bridge.mb_web_sh_end(a);
        case 35: return bridge.mb_web_wa_end(a);
        case 36: return bridge.mb_web_http_cancel(a);
        case 37: return bridge.mb_web_keep_awake(a);
        case 38: return bridge.mb_web_key_catch(a);
        case 39: return bridge.mb_web_ime_action(a);
        case 40: return bridge.mb_web_ime_let_go();
        case 41: return bridge.mb_web_haptic(a);
        case 42: return bridge.mb_web_view_close(a);
        case 43: return bridge.mb_web_st_unbind_video(a);
        case 44: return bridge.mb_web_st_close(a);
        case 45: return bridge.mb_web_st_flush(a, b);
        case 46: return bridge.mb_web_tm_close(a);
        case 47: return bridge.mb_web_ncall_end(a);
        case 48: return bridge.mb_web_pointer_lock(a);
        case 49: return bridge.mb_web_image_free(a);
        case 50: return bridge.mb_web_pdf_close(a);
        case 51: return bridge.mb_web_set_perf(a);
        case 52: return bridge.mb_web_finger_followed();
        default: throw new RangeError(`mb_web_dispatch_command: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_result(op, a, b) {
      switch (op) {
        case 0: return bridge.mb_web_midi_inputs();
        case 1: return bridge.mb_web_cl_text(a);
        case 2: return bridge.mb_web_cl_html(a);
        case 3: return bridge.mb_web_cl_png(a);
        case 4: return bridge.mb_web_cl_file_name(a, b);
        case 5: return bridge.mb_web_cl_file(a, b);
        case 6: return bridge.mb_web_pk_name(a, b);
        case 7: return bridge.mb_web_pk_bytes(a, b);
        case 8: return bridge.mb_web_pk_info(a, b);
        case 9: return bridge.mb_web_kp_where(a);
        case 10: return bridge.mb_web_shared_in();
        case 11: return bridge.mb_web_shared_in_file(a);
        case 12: return bridge.mb_web_wa_out(a);
        case 13: return bridge.mb_web_post_json();
        case 14: return bridge.mb_web_post_bytes();
        case 15: return bridge.mb_web_nt_text(a);
        case 16: return bridge.mb_web_view_site_next(a);
        case 17: return bridge.mb_web_view_site_body(a, b);
        case 18: return bridge.mb_web_view_site_state(a);
        case 19: return bridge.mb_web_view_text(a, b);
        case 20: return bridge.mb_web_view_still(a);
        case 21: return bridge.mb_web_st_next(a);
        case 22: return bridge.mb_web_tm_frame(a, b);
        case 23: return bridge.mb_web_tm_text(a, b);
        case 24: return bridge.mb_web_ncall_result(a);
        case 25: return bridge.mb_web_perf_where();
        case 26: return bridge.mb_web_perf_read();
        case 27: return bridge.mb_web_preferred_languages();
        default: throw new RangeError(`mb_web_dispatch_result: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_metric(op, size, a, b) {
      switch (op) {
        case 0: return bridge.mb_web_font_cap_height(size, a, b);
        case 1: return bridge.mb_web_ime_inset();
        case 2: return bridge.mb_web_st_audio_played(a);
        case 3: return bridge.mb_web_st_audio_queued(a);
        case 4: return bridge.mb_web_st_audio_wanted(a);
        case 5: return bridge.mb_web_gpu_ms();
        case 6: return bridge.mb_web_mem_bytes();
        case 7: return bridge.mb_web_perf_size();
        case 8: return bridge.mb_web_touch_hold_wait();
        default: throw new RangeError(`mb_web_dispatch_metric: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_buffer(op, a, b, c, d, e, data, len) {
      switch (op) {
        case 0: return bridge.mb_web_layer_read_rgba_take(a, data, len);
        case 1: return bridge.mb_web_gpu3d_backend_name(data, len);
        case 2: return bridge.mb_web_gpu3d_texture_create(a, b, c, d, e, data, len);
        case 3: return bridge.mb_web_gpu3d_buffer_create(a, b, data, len);
        case 4: return bridge.mb_web_gpu3d_buffer_update(a, b, data, len);
        case 5: return bridge.mb_web_gpu3d_sampler_create(a, b, c, d, e, len);
        case 6: return bridge.mb_web_gpu3d_pipeline_create(a, data, len);
        case 7: return bridge.mb_web_gpu3d_take_failures(data, len);
        case 8: return bridge.mb_web_mic_poll(data, len);
        case 9: return bridge.mb_web_mic_read_pcm(data, len);
        case 10: return bridge.mb_web_tilt_poll(data, len);
        case 11: return bridge.mb_web_midi_poll(data, len);
        case 12: return bridge.mb_web_view_info(a, data);
        case 13: return bridge.mb_web_view_read_next(a, data);
        case 14: return bridge.mb_web_tm_select(a, b, c, d, e, len);
        case 15: return bridge.mb_web_gamepads(data, len);
        case 16: return bridge.mb_web_image_info(a, data);
        case 17: return bridge.mb_web_image_pixels(a, data, len);
        case 18: return bridge.mb_web_pdf_page_load(a, b, c);
        case 19: return bridge.mb_web_gpu_waits(data);
        case 20: return bridge.mb_web_audio_out(a, b, c, d, data, len);
        default: throw new RangeError(`mb_web_dispatch_buffer: unknown opcode ${op}`);
      }
    },
    mb_web_audio_out(action, rateOrId, channels, capacity, data, len) {
      if (action === 0) {
        if (!canOpenAudioOut() || rateOrId <= 0 || channels !== 2 || capacity <= 0 || capacity > 1048576) return 0;
        const out = openAudioOut(rateOrId, capacity);
        if (!out) return 0;
        const id = nextAudioOutput++;
        audioOutputs.set(id, out);
        host()?.audioOutStops?.add(closeAudioOutputs);
        return id;
      }
      const out = audioOutputs.get(rateOrId);
      if (!out) return action === 3 ? 3 : 0;
      if (action === 1) return len > 0 && !(len % 2) ? out.write(f32View(data, len)) : 0;
      if (action === 2) return out.queued();
      if (action === 3) return out.state();
      if (action === 4) out.resume();
      if (action === 5) {
        audioOutputs.delete(rateOrId);
        if (!audioOutputs.size) host()?.audioOutStops?.delete(closeAudioOutputs);
        out.close();
      }
      return 0;
    },
    mb_web_dispatch_output(op, a, b, size, out) {
      switch (op) {
        case 0: return bridge.mb_web_font_metrics(size, a, b, out);
        case 1: return bridge.mb_web_glyphs_ahead(out, a);
        case 2: return bridge.mb_web_pointer_delta(out);
        case 3: return bridge.mb_web_pdf_page_size(a, b, out);
        default: throw new RangeError(`mb_web_dispatch_output: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_send(op, a, data, len, b, c, x, y, w, h) {
      switch (op) {
        case 0: return bridge.mb_web_run(data, len);
        case 1: return bridge.mb_web_set_site_name(data, len);
        case 2: return bridge.mb_web_a11y_tree(data, len);
        case 3: return bridge.mb_web_update_apply(data, len);
        case 4: return bridge.mb_web_face_set_features(a, b, data, len);
        case 5: return bridge.mb_web_set_ime(a, x, y, w, h, data, len, b, c);
        case 6: return bridge.mb_web_text_menu_own(data, len);
        case 7: return bridge.mb_web_clipboard_set(data, len);
        case 8: return bridge.mb_web_clipboard_set_then(data, len, a);
        case 9: return bridge.mb_web_clipboard_image_then(data, len, a);
        case 10: return bridge.mb_web_clipboard_image_finish(a, data, len);
        case 11: return bridge.mb_web_clipboard_secret_then(data, len, x, a);
        case 12: return bridge.mb_web_system_tip(data, len);
        case 13: return bridge.mb_web_frame_awaiting(a, data, len);
        case 14: return bridge.mb_web_window_set_title(a, data, len);
        case 15: return bridge.mb_web_ws_close(a, b, data, len);
        case 16: return bridge.mb_web_nt_cancel(data, len);
        case 17: return bridge.mb_web_view_read_answer(a, b, data, len, x, c);
        case 18: return bridge.mb_web_view_site_head(a, b, c, data, len);
        case 19: return bridge.mb_web_view_site_chunk(a, b, data, len);
        case 20: return bridge.mb_web_view_site_end(a, b, data, len);
        case 21: return bridge.mb_web_view_site_load(a, data, len);
        case 22: return bridge.mb_web_view_tell(a, b, data, len);
        case 23: return bridge.mb_web_st_h264(a, data, len, b, c);
        case 24: return bridge.mb_web_st_hevc(a, data, len, b, c);
        case 25: return bridge.mb_web_st_av1(a, data, len, b, c);
        case 26: return bridge.mb_web_st_frame(a, data, len, b, x);
        case 27: return bridge.mb_web_st_jpeg(a, data, len, x);
        case 28: return bridge.mb_web_st_audio(a, data, len);
        case 29: return bridge.mb_web_st_pointer(a, data, len, x, y, w, h);
        case 30: return bridge.mb_web_tm_write(a, data, len);
        case 31: return bridge.mb_web_perf_line(data, len);
        default: throw new RangeError(`mb_web_dispatch_send: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_input(op, a, data, len, b, size, out, cap) {
      switch (op) {
        case 0: return bridge.mb_web_utc_offset_min(size);
        case 1: return bridge.mb_web_glyph_ink_bbox(data, len, size, a, b, out, cap);
        case 2: return bridge.mb_web_text_key(data, len, size, a, b);
        case 3: return bridge.mb_web_face_add(a, data, len, b);
        case 4: return bridge.mb_web_face_add_bytes(a, data, len, b);
        case 5: return bridge.mb_web_shader_create(a, data, len);
        case 6: return bridge.mb_web_gpu3d_pipelines_create(data, a, out, cap);
        case 7: return bridge.mb_web_midi_open(data, len);
        case 8: return bridge.mb_web_windows(a, b, data, len);
        case 9: return bridge.mb_web_sh_append(a, data, len);
        case 10: return bridge.mb_web_cs_known(data, len);
        case 11: return bridge.mb_web_wa_get(data, len);
        case 12: return bridge.mb_web_post_drop(data, len);
        case 13: return bridge.mb_web_ws_send_bin(a, data, len);
        case 14: return bridge.mb_web_ws_send_text(a, data, len);
        case 15: return bridge.mb_web_view_open(a, data, len);
        case 16: return bridge.mb_web_st_bind_video(a, data, len);
        case 17: return bridge.mb_web_image_load(data, len, a);
        case 18: return bridge.mb_web_image_load_bytes(data, len, a);
        case 19: return bridge.mb_web_pdf_open(data, len);
        case 20: return bridge.mb_web_open_url(data, len);
        default: throw new RangeError(`mb_web_dispatch_input: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_text(op, id, p1, n1, p2, n2) {
      switch (op) {
        case 0: return bridge.mb_web_app_said(p1, n1);
        case 1: return bridge.mb_web_store_read(p1, n1);
        case 2: return bridge.mb_web_cs_decode(p1, n1, p2, n2);
        case 3: return bridge.mb_web_view_luma(id, p1);
        default: throw new RangeError(`mb_web_dispatch_text: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_request(op, id, p1, n1, p2, n2, p3, n3, p4, n4, flags) {
      switch (op) {
        case 0: return bridge.mb_web_shader_create_wgsl(id, p1, n1, p2, n2);
        case 1: return bridge.mb_web_kp_begin(p1, n1, p2, n2, id);
        case 2: return bridge.mb_web_store_write(p1, n1, p2, n2);
        case 3: return bridge.mb_web_save_file(p1, n1, p2, n2);
        case 4: return bridge.mb_web_sh_begin(p1, n1, p2, n2);
        case 5: return bridge.mb_web_share(p1, n1, p2, n2, p3, n3, p4, n4);
        case 6: return bridge.mb_web_http_open(id, p1, n1, p2, n2, p3, n3, p4, n4);
        case 7: return bridge.mb_web_http_open_opts(id, p1, n1, p2, n2, p3, n3, p4, n4, flags);
        case 8: return bridge.mb_web_ws_open(id, p1, n1, p2, n2);
        case 9: return bridge.mb_web_ncall_call(p1, n1, p2, n2);
        case 10: return bridge.mb_web_locale_compare(p1, n1, p2, n2, p3, n3);
        default: throw new RangeError(`mb_web_dispatch_request: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_publish(op, p1, n1, p2, n2, p3, n3, p4, n4, p5, n5, id) {
      switch (op) {
        case 0: return bridge.mb_web_app_tell(p1, n1, p2, n2);
        case 1: return bridge.mb_web_post(p1, n1, p2, n2);
        case 2: return bridge.mb_web_clipboard_set_html_then(p1, n1, p2, n2, id);
        case 3: return bridge.mb_web_cl_set(p1, n1, p2, n2, p3, n3);
        case 4: return bridge.mb_web_nt_show(p1, n1, p2, n2, p3, n3, p4, n4, p5, n5, id);
        case 5: return bridge.mb_web_st_codec(id, p1, n1, p2, n2);
        default: throw new RangeError(`mb_web_dispatch_publish: unknown opcode ${op}`);
      }
    },
    mb_web_dispatch_geometry(op, a, b, x, y, w, h, c, d, e) {
      switch (op) {
        case 0: return bridge.mb_web_frames_paced(x);
        case 1: return bridge.mb_web_wake_after(x);
        case 2: return bridge.mb_web_scroll_shift(x, y, w, h, a, b);
        case 3: return bridge.mb_web_glass_light_angle(x);
        case 4: return bridge.mb_web_text_menu(a, x, y, w, h, b);
        case 5: return bridge.mb_web_view_control(a, b, x);
        case 6: return bridge.mb_web_st_show(a, x);
        case 7: return bridge.mb_web_st_audio_volume(a, x);
        case 8: return bridge.mb_web_st_pointer_at(a, x, y, b);
        case 9: return bridge.mb_web_st_direct(a, x, y, b);
        case 10: return bridge.mb_web_tm_resize(a, b, c, d, e);
        case 11: return bridge.mb_web_tm_scroll(a, b, c);
        default: throw new RangeError(`mb_web_dispatch_geometry: unknown opcode ${op}`);
      }
    },

    mb_web_last_bytes_len() {
      return lastBytesLen | 0;
    },

    mb_web_run(titlePtr, titleLen) {
      const H = host();
      const title = rt.readUtf8(titlePtr, titleLen);
      state.lastTitle = title;
      const curWid = () => (H && typeof H.windows === "function" ? (H.windows(4) | 0) : 0);
      H.run(
        title,
        (w, h, scale, now) => {
          const exp = wasm();
          if (!exp || !exp.web_frame) return;
          const t0 = performance.now();
          exp.web_frame(curWid(), w, h, scale, now);
          if (dead) return;
          const dt = performance.now() - t0;
          frameTimes.push(dt);
          if (frameTimes.length > 240) frameTimes.shift();
          if (!firstFrameReported) {
            firstFrameReported = true;
            if (perfHooks.onFirstFrame) {
              const startT = t0;
              if (H && typeof H.addOnFirstPresented === "function") {
                H.addOnFirstPresented(() => { if (!dead) perfHooks.onFirstFrame(performance.now() - startT); });
              } else if (H && typeof H.isShaderWaiting === "function" && H.isShaderWaiting() && typeof H.setOnFirstPresented === "function") {
                H.setOnFirstPresented(() => { if (!dead) perfHooks.onFirstFrame(performance.now() - startT); });
              } else {
                perfHooks.onFirstFrame(dt);
              }
            }
          }
          if (perfHooks.onFrame) perfHooks.onFrame(dt);
        },
        (kind, x, y, btn) => {
          const exp = wasm();
          if (!exp || !exp.web_pointer) return;
          exp.web_pointer(curWid(), kind | 0, x, y, btn | 0);
          H.requestFrame();
        },
        (x, y, dx, dy, phase) => {
          const exp = wasm();
          if (!exp || !exp.web_wheel) return;
          exp.web_wheel(curWid(), x, y, dx, dy, phase | 0);
          H.requestFrame();
        },
        (code, mods) => {
          modsHeld = mods | 0;
          const exp = wasm();
          if (!exp || !exp.web_key) return;
          exp.web_key(curWid(), code | 0, mods | 0);
          H.requestFrame();
        },
        (kind, text, a, b) => {
          const exp = wasm();
          if (!exp || !exp.web_text) return;
          const cptr = enter(rt.mkCStr, rt, [text]);
          if (dead) return;
          try {
            exp.web_text(curWid(), kind | 0, cptr, a | 0, b | 0);
          } finally {
            if (!dead) rt.rawFree(Number(cptr));
          }
          if (!dead) H.requestFrame();
        },
      );
      if (H && typeof H.stopped === "function" && H.stopped()) {
        markStopped(new Error("host stopped during startup"));
      } else {
        attachDesktopListeners();
        if (H && typeof H.setKeyPhysical === "function") {
          H.setKeyPhysical((flags, location, keyCode, mods, code, key) => {
            const exp = wasm();
            if (!exp || !exp.web_key_physical) return;
            const cptr = enter(rt.mkCStr, rt, [`${code}\n${key}`]);
            if (dead) return;
            try {
              exp.web_key_physical(curWid(), flags | 0, location | 0, keyCode | 0, mods | 0, cptr);
            } finally {
              if (!dead) rt.rawFree(Number(cptr));
            }
            if (!dead) H.requestFrame();
          });
        }
        if (H && typeof H.setPinch === "function") {
          H.setPinch((phase, wx, wy, mag, mods) => {
            const exp = wasm();
            if (!exp || typeof exp.web_pinch !== "function") return false;
            const claimed = !!exp.web_pinch(curWid(), phase | 0, wx, wy, mag, mods | 0);
            if (!dead && (claimed || phase >= 3)) H.requestFrame();
            return claimed;
          });
        }
        if (H && typeof H.setIdlePrewarm === "function") {
          const rawExp = rt.getExports();
          if (rawExp && typeof rawExp.web_idle_prewarm === "function") {
            H.setIdlePrewarm((step) => {
              const cur = wasm();
              if (!cur || typeof cur.web_idle_prewarm !== "function") return 0;
              return cur.web_idle_prewarm(step | 0) ? 1 : 0;
            });
          }
        }
      }
    },

    mb_web_now() {
      const H = host();
      return H && H.now ? H.now() : performance.now();
    },
    mb_web_wall_ms() {
      const H = host();
      return H && H.wallMs ? H.wallMs() : Date.now();
    },
    mb_web_utc_offset_min(ms) {
      const H = host();
      return (H && H.utcOffsetMin ? H.utcOffsetMin(ms) : -new Date(ms).getTimezoneOffset()) | 0;
    },
    mb_web_event_time() {
      const H = host();
      return H && H.eventTime ? H.eventTime() : -1;
    },
    mb_web_request_frame() {
      const H = host();
      if (H && H.requestFrame) H.requestFrame();
    },
    mb_web_wake_now() {
      const H = host();
      if (H && H.requestFrame) H.requestFrame();
    },
    invar_hostapi_set_native_wake() {},
    invar_hostapi_get_native_wake() {
      return 0n;
    },
    invar_hostapi_call_native_wake() {
      const H = host();
      if (H && H.requestFrame) H.requestFrame();
    },
    invar_hostapi_set_native_log() {},
    invar_hostapi_get_native_log() {
      return 0n;
    },
    // Browser builds always forward `hostapi::log` directly to `H.log`/`console.log` (no wasm Tester).
    // Repeated per-frame `HANG ` diagnostics (e.g. under CPU throttling) are rate-limited to 1/s while
    // always delivering the first occurrence immediately, reporting suppressed counts on the next emission,
    // and never throttling non-HANG logs or errors.
    invar_hostapi_call_native_log(sPtr, sLen) {
      const H = host();
      const len = Number(sLen);
      const mem = rt.getMemory && rt.getMemory();
      const p = Number(sPtr);
      const isHangPrefix =
        len >= 5 && mem && p >= 0 && p + 5 <= mem.buffer.byteLength &&
        (() => {
          const b = new Uint8Array(mem.buffer, p, 5);
          return b[0] === 72 && b[1] === 65 && b[2] === 78 && b[3] === 71 && b[4] === 32; // "HANG "
        })();
      if (isHangPrefix && !(H && H.env && H.env("INVAR_LOG_ALL_HANGS") === "1")) {
        const now = typeof performance !== "undefined" && performance.now ? performance.now() : Date.now();
        const dt = now - lastHangLogMs;
        if (dt >= 0 && dt < HANG_LOG_MIN_INTERVAL_MS) {
          hangSuppressed++;
          return 1;
        }
        const dropped = hangSuppressed;
        hangSuppressed = 0;
        lastHangLogMs = now;
        const base = rt.readUtf8(sPtr, sLen);
        const s = dropped > 0 ? `${base} (+${dropped} suppressed)` : base;
        if (H && H.log) H.log(s);
        else console.log(s);
        return 1;
      }
      const s = rt.readUtf8(sPtr, sLen);
      if (H && H.log) H.log(s);
      else console.log(s);
      return 1;
    },
    // A page cannot read the system's idle time: `hostapi::system_idle_seconds()` is -1 in a browser.
    invar_hostapi_set_native_idle() {},
    invar_hostapi_get_native_idle() {
      return 0n;
    },
    invar_hostapi_call_native_idle() {
      return -1;
    },
    // Display capture streams are not available in a browser: `hostapi::display_capture_stream_prewarm()` is a no-op.
    invar_hostapi_set_native_capture_prewarm() {},
    invar_hostapi_get_native_capture_prewarm() {
      return 0n;
    },
    invar_hostapi_call_native_capture_prewarm() {},
    // A page shapes text on its UI thread only: `hostapi::shape_detached_able()` is false in a browser.
    invar_hostapi_set_native_shape() {},
    invar_hostapi_get_native_shape() {
      return 0n;
    },
    invar_hostapi_call_native_shape() {
      return -1;
    },
    invar_hostapi_test_shape_cb_ptr() {
      return 0n;
    },
    invar_hostapi_set_native_glyph_ink_bbox() {},
    invar_hostapi_get_native_glyph_ink_bbox() {
      return 0n;
    },
    invar_hostapi_call_native_glyph_ink_bbox() {
      return -1;
    },
    invar_hostapi_test_glyph_ink_bbox_cb_ptr() {
      return 0n;
    },
    invar_hostapi_test_shape_set_gen() {},
    invar_hostapi_test_shape_hits() {
      return 0n;
    },
    invar_hostapi_test_shape_reset() {},
    // No prewarm shaper thread in a page (`hostapi::prewarm_open()` is 0: ui::RichPrewarmer::new asks nothing).
    invar_hostapi_prewarm_open() {
      return 0;
    },
    invar_hostapi_prewarm_submit() {
      return 0;
    },
    invar_hostapi_prewarm_cancel() {},
    invar_hostapi_prewarm_close() {},
    invar_hostapi_prewarm_ready() {
      return 0;
    },
    invar_hostapi_prewarm_peek() {
      return 0;
    },
    invar_hostapi_prewarm_take() {
      return -1;
    },
    invar_hostapi_prewarm_skip() {
      return 0;
    },
    invar_hostapi_prewarm_bytes() {
      return 0n;
    },
    invar_hostapi_prewarm_wakes() {
      return 0n;
    },
    invar_hostapi_prewarm_wakes_reset() {},
    invar_hostapi_render_wake_enter() {
      renderWakeDepth++;
    },
    invar_hostapi_render_wake_leave() {
      if (renderWakeDepth > 0) renderWakeDepth--;
    },
    invar_hostapi_in_render_wake() {
      return renderWakeDepth > 0 ? 1 : 0;
    },
    invar_hostapi_prewarm_started() {
      return 0;
    },
    invar_hostapi_prewarm_slots() {
      return 0;
    },
    invar_hostapi_prewarm_shaped() {
      return 0n;
    },
    invar_hostapi_prewarm_wait_idle() {
      return 1;
    },
    invar_hostapi_prewarm_test_hold() {},
    invar_hostapi_prewarm_test_wait_held() {
      return 0;
    },
    // A page has no process environment: `hostapi::process_env(name)` is "" (its query parameters are `env`'s).
    invar_hostapi_env_get() {
      return -1n;
    },
    invar_hostapi_set_native_picked() {},
    invar_hostapi_get_native_pk_read() {
      return 0n;
    },
    invar_hostapi_get_native_pk_release() {
      return 0n;
    },
    invar_hostapi_call_native_pk_read(_file, _start, _end, metaPtr) {
      const mem = rt.getMemory();
      const p = Number(metaPtr);
      if (mem && p > 0 && (p & 3) === 0 && p + 8 <= mem.buffer.byteLength) {
        const meta = new Int32Array(mem.buffer, p, 2);
        meta[0] = -1;
        meta[1] = 0;
      }
      return 0n;
    },
    invar_hostapi_free_buf(ptr) {
      if (ptr && rt.freePtr) rt.freePtr(ptr);
    },
    // hostapi/src/bridge_wasm.pion. Preserve handled pointers and error codes.
    invar_hostapi_dispatch_file(op, id, handled, data, len, mime, mimeLen) {
      switch (op) {
        case 0: return bridge.invar_hostapi_call_native_pk_release(id);
        case 1: return bridge.invar_hostapi_call_native_kp_begin(data, len, mime, mimeLen, id, handled);
        case 2: return bridge.invar_hostapi_call_native_kp_append(id, data, len, handled);
        case 3: return bridge.invar_hostapi_call_native_kp_finish(id);
        case 4: return bridge.invar_hostapi_call_native_kp_state(id, handled);
        case 5: return bridge.invar_hostapi_call_native_kp_end(id);
        default: throw new RangeError(`invar_hostapi_dispatch_file: unknown opcode ${op}`);
      }
    },
    invar_hostapi_call_native_pk_release(file) {
      const H = host();
      if (H && H.pickRelease) H.pickRelease(file | 0);
      return 1;
    },
    invar_hostapi_set_native_keep() {},
    invar_hostapi_get_native_kp_begin() { return 0n; },
    invar_hostapi_get_native_kp_append() { return 0n; },
    invar_hostapi_get_native_kp_finish() { return 0n; },
    invar_hostapi_get_native_kp_state() { return 0n; },
    invar_hostapi_get_native_kp_where() { return 0n; },
    invar_hostapi_get_native_kp_end() { return 0n; },
    invar_hostapi_call_native_kp_begin(namePtr, nameLen, mimePtr, mimeLen, way, handledPtr) {
      const mem = rt.getMemory();
      const hp = Number(handledPtr);
      if (mem && hp > 0 && (hp & 3) === 0 && hp + 4 <= mem.buffer.byteLength) {
        new Int32Array(mem.buffer, hp, 1)[0] = 1;
      }
      const H = host();
      return H && H.keepBegin
        ? (H.keepBegin(rt.readUtf8(namePtr, nameLen), rt.readUtf8(mimePtr, mimeLen), way | 0) | 0)
        : 0;
    },
    invar_hostapi_call_native_kp_append(id, dataPtr, dataLen, handledPtr) {
      const mem = rt.getMemory();
      const hp = Number(handledPtr);
      if (mem && hp > 0 && (hp & 3) === 0 && hp + 4 <= mem.buffer.byteLength) {
        new Int32Array(mem.buffer, hp, 1)[0] = 1;
      }
      const H = host();
      return H && H.keepAppend ? (H.keepAppend(id | 0, u8Slice(dataPtr, dataLen)) | 0) : 0;
    },
    invar_hostapi_call_native_kp_finish(id) {
      const H = host();
      if (H && H.keepFinish) H.keepFinish(id | 0);
      return 1;
    },
    invar_hostapi_call_native_kp_state(id, handledPtr) {
      const mem = rt.getMemory();
      const hp = Number(handledPtr);
      if (mem && hp > 0 && (hp & 3) === 0 && hp + 4 <= mem.buffer.byteLength) {
        new Int32Array(mem.buffer, hp, 1)[0] = 1;
      }
      const H = host();
      return H && H.keepState ? (H.keepState(id | 0) | 0) : 3;
    },
    invar_hostapi_call_native_kp_where(id, metaPtr) {
      const H = host();
      const s = H && H.keepWhere ? String(H.keepWhere(id | 0) || "") : "";
      const enc = new TextEncoder().encode(s);
      const outPtr = enc.length > 0 ? rt.imports.pion_rt.pion_ptr_alloc(BigInt(enc.length)) : 0n;
      const mem = rt.getMemory();
      const wrote = !!(mem && outPtr && enc.length > 0);
      if (wrote) {
        new Uint8Array(mem.buffer, Number(outPtr), enc.length).set(enc);
      }
      const mp = Number(metaPtr);
      if (mem && mp > 0 && (mp & 3) === 0 && mp + 8 <= mem.buffer.byteLength) {
        const meta = new Int32Array(mem.buffer, mp, 2);
        meta[0] = 0;
        meta[1] = wrote ? enc.length : 0;
      }
      return wrote ? outPtr : 0n;
    },
    invar_hostapi_call_native_kp_end(id) {
      const H = host();
      if (H && H.keepEnd) H.keepEnd(id | 0);
      return 1;
    },
    invar_hostapi_test_kp_begin_cb_ptr() { return 0n; },
    invar_hostapi_test_kp_append_cb_ptr() { return 0n; },
    invar_hostapi_test_kp_finish_cb_ptr() { return 0n; },
    invar_hostapi_test_kp_state_cb_ptr() { return 0n; },
    invar_hostapi_test_kp_where_cb_ptr() { return 0n; },
    invar_hostapi_test_kp_end_cb_ptr() { return 0n; },
    invar_hostapi_test_kp_begin_hits() { return 0n; },
    invar_hostapi_test_kp_append_bytes() { return 0n; },
    invar_hostapi_test_kp_finish_hits() { return 0n; },
    invar_hostapi_test_kp_end_hits() { return 0n; },
    invar_hostapi_test_kp_reset() {},
    mb_web_frames_paced(hz) {
      const H = host();
      if (!H) return;
      if (H.framesPaced) H.framesPaced(hz);
      else if (H.requestFrame) H.requestFrame();
    },
    mb_web_wake_after(ms) {
      const H = host();
      if (H && H.wakeAfter) H.wakeAfter(ms);
    },
    mb_web_touch_hold_wait() {
      const H = host();
      return H && H.touchHoldWaitMs ? H.touchHoldWaitMs() : 0;
    },
    mb_web_own_clock() {
      const H = host();
      return H && H.ownClock && H.ownClock() ? 1 : 0;
    },
    mb_web_wheel_kept(kept) {
      const H = host();
      if (H) H.wheelKept = !!kept;
    },
    mb_web_finger_followed() {
      const H = host();
      if (H) H.fingerFollowed = true;
    },
    mb_web_menu_kept(kept) {
      const H = host();
      if (H) H.menuKept = !!kept;
    },
    mb_web_mods_held() {
      const H = host();
      const hm = H && H.modsHeld ? (H.modsHeld() | 0) : 0;
      return (modsHeld | hm) | 0;
    },
    mb_web_non_mod_keys_held() {
      const H = host();
      if (H && H.nonModKeysHeld) return H.nonModKeysHeld() | 0;
      return nonModKeys.size | 0;
    },
    mb_web_non_mod_key_down_seq() {
      const H = host();
      if (H && H.nonModKeyDownSeq) return H.nonModKeyDownSeq() | 0;
      return nonModKeyDownSeq | 0;
    },

    // App callbacks, page lifecycle, appearance & badge
    mb_web_app_said(namePtr, nameLen) {
      const H = host();
      const name = rt.readUtf8(namePtr, nameLen);
      if (name === "invar.page.location") {
        const v = H && H.historyLocation ? H.historyLocation() : (typeof location !== "undefined" ? location.pathname + location.search + location.hash : "");
        return rt.mkCStr(String(v || ""));
      }
      if (name === "invar.page.loaded_title") {
        const v = H && H.loadedTitle ? H.loadedTitle() : (typeof document !== "undefined" ? document.title : "");
        return rt.mkCStr(String(v || ""));
      }
      const c = H && H.appCalls;
      const v = c && c.said ? c.said(name) : "";
      return rt.mkCStr(typeof v === "string" ? v : "");
    },
    mb_web_app_tell(namePtr, nameLen, argPtr, argLen) {
      const H = host();
      const name = rt.readUtf8(namePtr, nameLen);
      const arg = rt.readUtf8(argPtr, argLen);
      if (name === "invar.page.title") {
        state.lastTitle = arg;
        if (H && H.setPageTitle) H.setPageTitle(arg);
        else if (typeof document !== "undefined") document.title = arg;
        return;
      }
      if (name === "invar.page.theme_color") {
        if (H && H.setThemeColor) H.setThemeColor(arg);
        return;
      }
      if (name === "invar.page.cjk_face") {
        if (H && H.setCjkFace) {
          try {
            const o = JSON.parse(arg);
            H.setCjkFace(o.face, o.step, o.families);
          } catch {}
        }
        return;
      }
      if (name === "invar.page.history_push") {
        if (H && H.historyPush) H.historyPush(arg);
        else if (typeof history !== "undefined") history.pushState(null, "", arg);
        return;
      }
      if (name === "invar.page.history_replace") {
        if (H && H.historyReplace) H.historyReplace(arg);
        else if (typeof history !== "undefined") history.replaceState(null, "", arg);
        return;
      }
      if (name === "invar.page.history_back") {
        if (H && H.historyBack) H.historyBack();
        else if (typeof history !== "undefined") history.back();
        return;
      }
      const c = H && H.appCalls;
      if (c && c.tell) c.tell(name, arg);
    },
    mb_web_set_site_name(namePtr, nameLen) {
      const H = host();
      if (H) H.siteName = rt.readUtf8(namePtr, nameLen);
    },
    mb_web_set_dark(dark) {
      state.dark = !!dark;
      const H = host();
      if (H && H.setDark) H.setDark(!!dark);
      if (typeof document !== "undefined" && document.documentElement) {
        document.documentElement.style.colorScheme = dark ? "dark" : "light";
      }
    },
    mb_web_set_badge(n) {
      state.badge = n | 0;
      if (typeof navigator === "undefined") return;
      try {
        if ((n | 0) > 0 && typeof navigator.setAppBadge === "function") {
          navigator.setAppBadge(n | 0).catch(() => {});
        } else if ((n | 0) <= 0 && typeof navigator.clearAppBadge === "function") {
          navigator.clearAppBadge().catch(() => {});
        }
      } catch {}
    },
    mb_web_full_screen() {
      return typeof document !== "undefined" && !!document.fullscreenElement ? 1 : 0;
    },
    mb_web_set_full_screen(on) {
      if (typeof document === "undefined") return;
      try {
        if (on) {
          if (!document.fullscreenElement && document.documentElement && document.documentElement.requestFullscreen) {
            document.documentElement.requestFullscreen().catch(() => {});
          }
        } else if (document.fullscreenElement && document.exitFullscreen) {
          document.exitFullscreen().catch(() => {});
        }
      } catch {}
    },
    mb_web_window_inset() {
      if (typeof navigator !== "undefined" && navigator.windowControlsOverlay && navigator.windowControlsOverlay.visible) {
        return 1;
      }
      return 0;
    },
    mb_web_set_color_gamut(code) {
      const H = host();
      if (H && typeof H.setColorGamut === "function") {
        return H.setColorGamut(code | 0) ? 1 : 0;
      }
      return (code | 0) === 0 ? 1 : 0;
    },
    mb_web_surface_gamut() {
      const H = host();
      if (H && typeof H.surfaceGamut === "function") {
        return H.surfaceGamut() | 0;
      }
      return 0;
    },
    mb_web_font_scale() {
      const H = host();
      if (H && typeof H.fontScale === "function") return H.fontScale();
      if (typeof window === "undefined" || typeof document === "undefined" || !document.documentElement) return 1.0;
      const root = document.documentElement;
      const dpr = window.devicePixelRatio || 1;
      if (bridgeFontScaleVal !== null && bridgeFontScaleRoot === root && bridgeFontScaleDpr === dpr) {
        return bridgeFontScaleVal;
      }
      const canCache = armBridgeFontScale(root);
      let scale = 1.0;
      try {
        const px = parseFloat(window.getComputedStyle(root).fontSize);
        if (Number.isFinite(px) && px > 4 && px < 128) scale = px / 16.0;
      } catch {}
      if (canCache) {
        bridgeFontScaleVal = scale;
        bridgeFontScaleDpr = dpr;
      }
      return scale;
    },
    mb_web_a11y_on() {
      const H = host();
      if (H && H.a11yOn) return H.a11yOn() ? 1 : 0;
      return typeof document !== "undefined" && !!document.body ? 1 : 0;
    },
    mb_web_a11y_tree(sPtr, sLen) {
      const s = rt.readUtf8(sPtr, sLen);
      const H = host();
      if (H && H.a11yTree) {
        H.a11yTree(s);
        return;
      }
      applyA11yTree(s);
    },
    mb_web_over_done(openApp) {
      const s = globalThis.__mbshare;
      if (s && s.done) s.done(!!openApp);
    },
    mb_web_update_apply(_saidPtr, _saidLen) {
      if (typeof location !== "undefined" && typeof location.reload === "function") {
        location.reload();
      }
    },
    mb_web_post(chPtr, chLen, jsonPtr, jsonLen) {
      const H = host();
      if (H && H.post) H.post(rt.readUtf8(chPtr, chLen), rt.readUtf8(jsonPtr, jsonLen));
    },
    mb_web_drive(kind) {
      const H = host();
      return H && H.drive && H.drive(kind | 0) ? 1 : 0;
    },
    mb_web_word_at(textPtr, textLen, off) {
      const H = host();
      if (!H || !H.wordAt) return -1;
      return H.wordAt(rt.readUtf8(textPtr, textLen), off | 0);
    },

    // Multi-window & title
    mb_web_windows(op, wid, whatPtr, whatLen) {
      const H = host();
      if (!H || !H.windows) return 0;
      return H.windows(op | 0, wid | 0, rt.readUtf8(whatPtr, whatLen)) | 0;
    },
    mb_web_window_set_title(wid, titlePtr, titleLen) {
      const H = host();
      const t = rt.readUtf8(titlePtr, titleLen);
      state.lastTitle = t;
      if ((wid | 0) <= 0) {
        if (H && H.setPageTitle) H.setPageTitle(t);
        else if (typeof document !== "undefined") document.title = t;
      } else if (H && H.windows) {
        H.windows(5, wid | 0, t);
      }
    },

    // Text shaping & glyph atlas
    mb_web_font_metrics(size, weight, style, outPtr) {
      const H = host();
      const out = f64View(outPtr, 6);
      H.fontMetrics(size, weight | 0, style | 0, out);
    },
    mb_web_font_cap_height(size, weight, style) {
      const H = host();
      return H.fontCapHeight ? +H.fontCapHeight(size, weight | 0, style | 0) : -1;
    },
    mb_web_shape(textPtr, textLen, size, weight, style, outPtr, outLen) {
      const H = host();
      const s = rt.readUtf8(textPtr, textLen);
      const out = f64View(outPtr, outLen | 0);
      return H.shape(s, size, weight | 0, style | 0, out) | 0;
    },
    mb_web_glyph_ink_bbox(textPtr, textLen, size, weight, style, outPtr, outLen) {
      const H = host();
      if (!H?.glyphInkBBox || !outPtr || outLen < 7) return -1;
      const s = rt.readUtf8(textPtr, textLen);
      const out = f64View(outPtr, outLen | 0);
      return H.glyphInkBBox(s, size, weight | 0, style | 0, out) | 0;
    },
    mb_web_text_key(textPtr, textLen, size, weight, style) {
      const H = host();
      const s = rt.readUtf8(textPtr, textLen);
      return H.textKey(s, size, weight | 0, style | 0) | 0;
    },
    mb_web_glyph(key, outPtr) {
      const H = host();
      const out = f64View(outPtr, 8);
      H.glyph(key | 0, out);
    },
    mb_web_glyph_put(key, x, y) {
      const H = host();
      H.glyphPut(key | 0, x | 0, y | 0);
    },
    mb_web_glyph_picture(key, outPtr, outLen) {
      const H = host();
      const mem = rt.getMemory();
      const p = Number(outPtr), n = outLen | 0;
      if (!mem || !p || n <= 0) return 0;
      return H.glyphPicture(key | 0, new Uint8Array(mem.buffer, p, n)) ? 1 : 0;
    },
    mb_web_atlas_put(x, y, w, h, pxPtr, pxLen) {
      const H = host();
      return H.atlasPut(x | 0, y | 0, w | 0, h | 0, u8Slice(pxPtr, pxLen)) ? 1 : 0;
    },
    mb_web_glyphs_ahead_able() {
      const H = host();
      return H && typeof H.glyphsAheadAble === 'function' && H.glyphsAheadAble() ? 1 : 0;
    },
    mb_web_glyphs_ahead(keysPtr, n) {
      // Glyph keys to draw in the page's idle time (web/host.js H.glyphsAhead): read here, before this returns, as a
      // later growth of the Wasm memory would leave a view of it empty. Nothing drawn now.
      const H = host();
      const mem = rt.getMemory();
      const p = Number(keysPtr), c = n | 0;
      if (!H || typeof H.glyphsAhead !== 'function' || !mem || !(p > 0) || c <= 0) return;
      if (p % 4 !== 0 || p + c * 4 > mem.buffer.byteLength) return;
      H.glyphsAhead(new Int32Array(mem.buffer, p, c), c);
    },
    mb_web_atlas_size(colour) {
      const H = host();
      return H.atlasSize(!!colour) | 0;
    },
    mb_web_atlas_generation() {
      const H = host();
      return H.atlasGeneration() | 0;
    },
    mb_web_atlas_pages_most(colour) {
      const H = host();
      return H.atlasPagesMost ? H.atlasPagesMost(!!colour) | 0 : 1;
    },
    mb_web_atlas_pages_now(colour) {
      const H = host();
      return H.atlasPagesNow ? H.atlasPagesNow(!!colour) | 0 : 1;
    },
    mb_web_atlas_pages(colour, n) {
      const H = host();
      return H.atlasPages ? (H.atlasPages(!!colour, n | 0) ? 1 : 0) : (n === 1 ? 1 : 0);
    },
    mb_web_atlas_initial_size(colour) {
      const H = host();
      return H.atlasInitialSize ? H.atlasInitialSize(!!colour) | 0 : H.atlasSize(!!colour) | 0;
    },
    mb_web_face_add(face, pathPtr, pathLen, weight) {
      const H = host();
      if (!H || !H.faceAdd) return 0;
      return H.faceAdd(face | 0, rt.readUtf8(pathPtr, pathLen), weight | 0) ? 1 : 0;
    },
    mb_web_face_add_bytes(face, dataPtr, dataLen, weight) {
      const H = host();
      if (!H || !H.faceAddBytes) return 0;
      return H.faceAddBytes(face | 0, u8Slice(dataPtr, dataLen), weight | 0) ? 1 : 0;
    },
    mb_web_face_clear(face) {
      const H = host();
      if (H && H.faceClear) H.faceClear(face | 0);
    },
    mb_web_face_set_ligatures(face, on) {
      const H = host();
      if (H && H.faceSetLigatures) H.faceSetLigatures(face | 0, (on | 0) !== 0);
    },
    mb_web_face_set_features(face, declared, specPtr, specLen) {
      const H = host();
      if (H && H.faceSetFeatures) H.faceSetFeatures(face | 0, declared | 0, rt.readUtf8(specPtr, specLen));
    },
    mb_web_face_set_fallback(face, fallback) {
      const H = host();
      H?.faceSetFallback?.(face | 0, fallback | 0);
    },

    // Zero-copy direct Float32Array view over Pion FixedArray[Float] linear memory buffer!
    mb_web_present(bufPtr, count, r, g, b) {
      const H = host();
      const n = count | 0;
      const view = f32View(bufPtr, n * INST);
      H.present(view, n, r, g, b);
    },
    mb_web_groups_here() {
      return typeof host()?.groupSet === 'function' ? 1 : 0;
    },
    mb_web_group_set(id, inst, moves, n) {
      const H = host();
      if (H?.groupSet) H.groupSet(id | 0, f32View(inst, n * INST), f64View(moves, n), n | 0);
    },
    mb_web_group_drop(id) {
      host()?.groupSet?.(id | 0, null, null, 0);
    },
    mb_web_dirty(x, y, w, h) {
      const H = host();
      if (H && H.renderDirty) H.renderDirty(x, y, w, h);
    },
    mb_web_scroll_shift(cx, cy, cw, ch, dxPx, dyPx) {
      const H = host();
      if (!H) return;
      if (H.renderScrollShift) {
        H.renderScrollShift(cx, cy, cw, ch, dxPx | 0, dyPx | 0);
      } else if (((dxPx | 0) !== 0 || (dyPx | 0) !== 0) && H.renderDirty) {
        H.renderDirty(0, 0, -1, -1);
      }
    },
    mb_web_glass_light_angle(rad) {
      const H = host();
      if (H && H.glassLightAngle) H.glassLightAngle(rad);
    },
    mb_web_layer_supported() {
      const H = host();
      return H && H.layerSupported ? (H.layerSupported() | 0) : 0;
    },
    mb_web_layer_render(id, physW, physH, scale, ptr, count) {
      const H = host();
      if (!H || !H.layerRender) return 0;
      const n = count | 0;
      const view = f32View(ptr, n * INST);
      return H.layerRender(id | 0, physW | 0, physH | 0, scale, view, n) ? 1 : 0;
    },
    mb_web_layer_ready(id) {
      const H = host();
      return !H || !H.layerReady || H.layerReady(id | 0) ? 1 : 0;
    },
    mb_web_layer_destroy(id) {
      const H = host();
      if (H && H.layerDestroy) H.layerDestroy(id | 0);
    },
    mb_web_layer_read_rgba(id, outPtr, maxLen) {
      const H = host();
      const n = maxLen | 0;
      const p = Number(outPtr);
      if (!H || !H.layerReadRgba || (id | 0) <= 0 || !p || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p < 0 || p + n > mem.buffer.byteLength) return 0;
      const dst = new Uint8Array(mem.buffer, p, n);
      return H.layerReadRgba(id | 0, dst) | 0;
    },
    mb_web_layer_upload_rgba(id, physW, physH, ptr, len) {
      const H = host();
      const w = physW | 0, h = physH | 0, n = len | 0;
      const p = Number(ptr);
      if (!H || !H.layerUploadRgba || (id | 0) <= 0 || w <= 0 || h <= 0 || !p || n <= 0) return 0;
      if (n < w * h * 4) return 0;
      const mem = rt.getMemory();
      if (!mem || p < 0 || p + n > mem.buffer.byteLength) return 0;
      const src = new Uint8Array(mem.buffer, p, w * h * 4);
      return H.layerUploadRgba(id | 0, w, h, src) ? 1 : 0;
    },
    mb_web_layer_read_rgba_async(id) {
      const H = host();
      if (!H || !H.layerReadStart || (id | 0) <= 0) return 0;
      return H.layerReadStart(id | 0) | 0;
    },
    mb_web_layer_read_rgba_take(reqId, outPtr, maxLen) {
      const H = host();
      const n = maxLen | 0;
      const p = Number(outPtr);
      if (!H || !H.layerReadTake || (reqId | 0) <= 0 || !p || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p < 0 || p + n > mem.buffer.byteLength) return 0;
      const dst = new Uint8Array(mem.buffer, p, n);
      return H.layerReadTake(reqId | 0, dst) | 0;
    },
    mb_web_layer_read_rgba_cancel(reqId) {
      const H = host();
      if (H && H.layerReadCancel && (reqId | 0) > 0) H.layerReadCancel(reqId | 0);
    },
    mb_web_shader_create(id, glslPtr, glslLen) {
      const H = host();
      if (!H || !H.shaderCreate) return 0;
      const glsl = rt.readUtf8(glslPtr, glslLen);
      return H.shaderCreate(id | 0, glsl) ? 1 : 0;
    },
    mb_web_shader_create_wgsl(id, glslPtr, glslLen, wgslPtr, wgslLen) {
      const H = host();
      if (!H || !H.shaderCreate) return 0;
      const glsl = rt.readUtf8(glslPtr, glslLen);
      const wgsl = rt.readUtf8(wgslPtr, wgslLen);
      return H.shaderCreate(id | 0, glsl, wgsl) ? 1 : 0;
    },
    mb_web_shader_destroy(id) {
      const H = host();
      if (H && H.shaderDestroy) H.shaderDestroy(id | 0);
    },
    mb_web_shader_run(shaderId, targetLayerId, physW, physH, uPtr, nU, texPtr, nTex, flags) {
      const H = host();
      if (!H || !H.shaderRun) return 0;
      const nu = Math.min(64, Math.max(0, nU | 0));
      const nt = Math.min(4, Math.max(0, nTex | 0));
      const u = nu > 0 ? f64View(uPtr, nu) : new Float64Array(0);
      const tids = new Int32Array(nt);
      if (nt > 0) {
        const mem = rt.getMemory();
        const tp = Number(texPtr);
        if (!mem || !tp) return 0;
        const dv = new DataView(mem.buffer);
        // (a Pion FixedArray[Int]'s data: 4-byte slots)
        for (let i = 0; i < nt; i++) tids[i] = dv.getInt32(tp + i * 4, true);
      }
      return H.shaderRun(shaderId | 0, targetLayerId | 0, physW | 0, physH | 0, u, nu, tids, nt, flags | 0) ? 1 : 0;
    },
    mb_web_mesh_draw_batch(targetLayerId, physW, physH, clear, vertsPtr, nVerts, idxPtr, nIndices, cmdsPtr, nCmds) {
      const H = host();
      if (!H || !H.meshDrawBatch) return 0;
      const nv = nVerts | 0;
      const ni = nIndices | 0;
      const nc = nCmds | 0;
      if (nv < 0 || ni < 0 || nc < 0) return 0;
      const mem = rt.getMemory();
      if ((nv > 0 || ni > 0 || nc > 0) && !mem) return 0;
      let verts = null;
      if (nv > 0) {
        const vp = Number(vertsPtr);
        if (!vp || vp < 0 || (vp & 3) !== 0 || nv > Math.floor((mem.buffer.byteLength - vp) / 16)) return 0;
        verts = new Float32Array(mem.buffer, vp, nv * 4);
      }
      let indices = null;
      if (ni > 0) {
        const ip = Number(idxPtr);
        if (!ip || ip < 0 || (ip & 3) !== 0 || ni > Math.floor((mem.buffer.byteLength - ip) / 4)) return 0;
        indices = new Int32Array(mem.buffer, ip, ni);
      }
      let cmds = null;
      if (nc > 0) {
        const cp = Number(cmdsPtr);
        if (!cp || cp < 0 || (cp & 3) !== 0 || nc > Math.floor((mem.buffer.byteLength - cp) / 96)) return 0;
        cmds = new Float32Array(mem.buffer, cp, nc * 24);
      }
      return H.meshDrawBatch(
        targetLayerId | 0, physW | 0, physH | 0, (clear | 0) !== 0,
        verts, nv, indices, ni, cmds, nc,
      ) ? 1 : 0;
    },
    mb_web_gpu3d_caps() {
      const H = host();
      return H && H.gpu3dCaps ? (H.gpu3dCaps() | 0) : 0;
    },
    mb_web_gpu3d_backend_name(outPtr, cap) {
      const H = host();
      const p = Number(outPtr), n = cap | 0;
      if (!H || !H.gpu3dBackendName || !p || p < 0 || n <= 1) return 0;
      const name = String(H.gpu3dBackendName() || '');
      if (!name) return 0;
      const enc = new TextEncoder().encode(name);
      if (enc.byteLength <= 0 || enc.byteLength >= n) return 0;
      const mem = rt.getMemory();
      if (!mem || p > mem.buffer.byteLength || n > mem.buffer.byteLength - p) return 0;
      const dst = new Uint8Array(mem.buffer, p, enc.byteLength + 1);
      dst.set(enc, 0);
      dst[enc.byteLength] = 0;
      return enc.byteLength;
    },
    mb_web_gpu3d_texture_create(id, w, h, fmt, mipmaps, dataPtr, len) {
      const H = host();
      const tid = id | 0, tw = w | 0, th = h | 0, tfmt = fmt | 0, mips = mipmaps | 0;
      const n = len | 0, p = Number(dataPtr);
      if (!H || !H.gpu3dTextureCreate || tid <= 0 || tw <= 0 || th <= 0 || !p || p < 0 || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p > mem.buffer.byteLength || n > mem.buffer.byteLength - p) return 0;
      const data = new Uint8Array(mem.buffer, p, n);
      return H.gpu3dTextureCreate(tid, tw, th, tfmt, mips !== 0, data) ? 1 : 0;
    },
    mb_web_gpu3d_texture_destroy(id) {
      const H = host();
      if (H && H.gpu3dTextureDestroy && (id | 0) > 0) H.gpu3dTextureDestroy(id | 0);
    },
    mb_web_gpu3d_buffer_create(id, usage, dataPtr, len) {
      const H = host();
      const bid = id | 0, u = usage | 0, n = len | 0, p = Number(dataPtr);
      if (!H || !H.gpu3dBufferCreate || bid <= 0 || u < 0 || u > 3 || !p || p < 0 || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p > mem.buffer.byteLength || n > mem.buffer.byteLength - p) return 0;
      const data = new Uint8Array(mem.buffer, p, n);
      return H.gpu3dBufferCreate(bid, u, data) ? 1 : 0;
    },
    mb_web_gpu3d_buffer_update(id, offset, dataPtr, len) {
      const H = host();
      const bid = id | 0, off = offset | 0, n = len | 0, p = Number(dataPtr);
      if (!H || !H.gpu3dBufferUpdate || bid <= 0 || off < 0 || !p || p < 0 || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p > mem.buffer.byteLength || n > mem.buffer.byteLength - p) return 0;
      const data = new Uint8Array(mem.buffer, p, n);
      return H.gpu3dBufferUpdate(bid, off, data) ? 1 : 0;
    },
    mb_web_gpu3d_buffer_destroy(id) {
      const H = host();
      if (H && H.gpu3dBufferDestroy && (id | 0) > 0) H.gpu3dBufferDestroy(id | 0);
    },
    mb_web_gpu3d_sampler_create(id, wrapS, wrapT, mag, min, cmp) {
      const H = host();
      const sid = id | 0;
      if (!H || !H.gpu3dSamplerCreate || sid <= 0) return 0;
      return H.gpu3dSamplerCreate(sid, wrapS | 0, wrapT | 0, mag | 0, min | 0, cmp | 0) ? 1 : 0;
    },
    mb_web_gpu3d_sampler_destroy(id) {
      const H = host();
      if (H && H.gpu3dSamplerDestroy && (id | 0) > 0) H.gpu3dSamplerDestroy(id | 0);
    },
    mb_web_gpu3d_pipeline_create(id, descPtr, len) {
      const H = host();
      const pid = id | 0, n = len | 0, p = Number(descPtr);
      if (!H || !H.gpu3dPipelineCreate || pid <= 0 || !p || p < 0 || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p > mem.buffer.byteLength || n > mem.buffer.byteLength - p) return 0;
      const desc = new Uint8Array(mem.buffer, p, n);
      return H.gpu3dPipelineCreate(pid, desc) ? 1 : 0;
    },
    mb_web_gpu3d_pipelines_create(idsPtr, count, batchPtr, len) {
      const H = host();
      const cnt = count | 0, n = len | 0, ip = Number(idsPtr), bp = Number(batchPtr);
      if (!H || !H.gpu3dPipelinesCreate || cnt < 0 || cnt > 256 || n < 4 || n > 268435456) return 0;
      if (!bp || bp < 0) return 0;
      const mem = rt.getMemory();
      if (!mem || bp > mem.buffer.byteLength || n > mem.buffer.byteLength - bp) return 0;
      const ids = new Int32Array(cnt);
      if (cnt > 0) {
        if (!ip || ip < 0 || ip > mem.buffer.byteLength || cnt * 4 > mem.buffer.byteLength - ip) return 0;
        const dv = new DataView(mem.buffer);
        for (let i = 0; i < cnt; i++) {
          const id = dv.getInt32(ip + i * 4, true);
          if (id <= 0) return 0;
          ids[i] = id;
        }
      }
      const batch = new Uint8Array(mem.buffer, bp, n);
      return H.gpu3dPipelinesCreate(ids, batch) ? 1 : 0;
    },
    mb_web_gpu3d_batch_group_set(groupId) {
      const H = host();
      if (H && H.gpu3dBatchGroupSet) H.gpu3dBatchGroupSet(groupId | 0);
    },
    mb_web_gpu3d_pipeline_destroy(id) {
      const H = host();
      if (H && H.gpu3dPipelineDestroy && (id | 0) > 0) H.gpu3dPipelineDestroy(id | 0);
    },
    mb_web_gpu3d_pipeline_status(id) {
      const H = host();
      return H && H.gpu3dPipelineStatus ? H.gpu3dPipelineStatus(id | 0) | 0 : 1;
    },
    mb_web_gpu3d_last_error() {
      const H = host();
      return H && H.gpu3dLastError ? H.gpu3dLastError() | 0 : 0;
    },
    mb_web_gpu3d_pass_run(targetLayerId, physW, physH, targetFlags, passPtr, len) {
      const H = host();
      const lid = targetLayerId | 0, w = physW | 0, h = physH | 0, flags = targetFlags | 0;
      const n = len | 0, p = Number(passPtr);
      if (!H || !H.gpu3dPassRun || lid <= 0 || w <= 0 || h <= 0 || !p || p < 0 || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p > mem.buffer.byteLength || n > mem.buffer.byteLength - p) return 0;
      const pass = new Uint8Array(mem.buffer, p, n);
      return H.gpu3dPassRun(lid, w, h, flags, pass) ? 1 : 0;
    },
    mb_web_gpu3d_reset() {
      const H = host();
      if (H && H.gpu3dReset) H.gpu3dReset();
    },
    mb_web_gpu3d_take_failures(outPtr, maxPairs) {
      const H = host();
      const p = Number(outPtr), n = maxPairs | 0;
      if (!H || !H.gpu3dTakeFailures || !p || p < 0 || (p & 3) !== 0 || n <= 0) return 0;
      const mem = rt.getMemory();
      if (!mem || p > mem.buffer.byteLength || n * 8 > mem.buffer.byteLength - p) return 0;
      return H.gpu3dTakeFailures(new Int32Array(mem.buffer, p, n * 2), n) | 0;
    },
    mb_web_mic_start(bands) {
      const H = host();
      return H && H.micStart ? (H.micStart(bands | 0) ? 1 : 0) : 0;
    },
    mb_web_mic_stop() {
      const H = host();
      if (H && H.micStop) H.micStop();
    },
    mb_web_mic_poll(outPtr, maxLen) {
      const H = host();
      const n = maxLen | 0;
      if (!H || !H.micPoll || n < 4) return 0;
      const out = f64View(outPtr, n);
      if (out.length < 4) return 0;
      return H.micPoll(out, n) | 0;
    },
    mb_web_mic_read_pcm(outPtr, maxLen) {
      const H = host();
      const n = maxLen | 0;
      const p = Number(outPtr);
      if (!H || !H.micReadPcm || !p || p < 0 || n < 2) return 0;
      const mem = rt.getMemory();
      if (!mem || p + n > mem.buffer.byteLength) return 0;
      const out = new Uint8Array(mem.buffer, p, n);
      return H.micReadPcm(out, n) | 0;
    },
    mb_web_tilt_start() {
      const H = host();
      return H && H.tiltStart ? (H.tiltStart() ? 1 : 0) : 0;
    },
    mb_web_tilt_stop() {
      const H = host();
      if (H && H.tiltStop) H.tiltStop();
    },
    mb_web_tilt_poll(outPtr, maxLen) {
      const H = host();
      const n = maxLen | 0;
      if (!H || !H.tiltPoll || n < 5) return 0;
      const out = f64View(outPtr, n);
      if (out.length < 5) return 0;
      return H.tiltPoll(out, n) | 0;
    },
    mb_web_midi_start() {
      const H = host();
      return H && H.midiStart ? (H.midiStart() ? 1 : 0) : 0;
    },
    mb_web_midi_stop() {
      const H = host();
      if (H && H.midiStop) H.midiStop();
    },
    mb_web_midi_inputs() {
      const H = host();
      return rt.mkCStr(H && H.midiInputs ? String(H.midiInputs() || "[]") : "[]");
    },
    mb_web_midi_open(idPtr, idLen) {
      const H = host();
      if (!H || !H.midiOpen || !(Number(idLen) > 0)) return 0;
      return H.midiOpen(rt.readUtf8(idPtr, idLen)) | 0;
    },
    mb_web_midi_close(handle) {
      const H = host();
      if (H && H.midiClose) H.midiClose(handle | 0);
    },
    mb_web_midi_poll(outPtr, maxLen) {
      const H = host();
      const n = maxLen | 0;
      if (!H || !H.midiPoll || n < 4) return 0;
      const out = f64View(outPtr, n);
      if (out.length < 4) return 0;
      return H.midiPoll(out, n) | 0;
    },

    // IME, text menu & clipboard
    mb_web_set_ime(active, x, y, w, h, textPtr, textLen, selStart, selEnd) {
      const H = host();
      const text = rt.readUtf8(textPtr, textLen);
      state.lastIme = { active: !!active, x, y, w, h, text, selStart: selStart | 0, selEnd: selEnd | 0 };
      if (H && H.setIme) {
        H.setIme(!!active, x, y, w, h, text, selStart | 0, selEnd | 0);
      }
    },
    mb_web_text_menu(shown, x, y, w, h, can) {
      const H = host();
      if (H && H.textMenu) H.textMenu(shown | 0, x, y, w, h, can | 0);
    },
    mb_web_text_menu_own(wordsPtr, wordsLen) {
      const H = host();
      if (H && H.textMenuOwn) H.textMenuOwn(rt.readUtf8(wordsPtr, wordsLen));
    },
    mb_web_clipboard_set(sPtr, sLen) {
      const H = host();
      const s = rt.readUtf8(sPtr, sLen);
      clipWriteAttempt++;
      const seq = ++clipWriteSeq;
      const onOk = () => {
        secretCopied = null;
        secretSeq = 0;
        secretClearPending = false;
        state.lastClipboardText = s;
      };
      if (H && H.clipboardSet) {
        try {
          const r = H.clipboardSet(s);
          if (r && typeof r.then === "function") {
            clipInFlight.add(seq);
            Promise.resolve(r).then((v) => v !== false, () => false).then((ok) => finishClipWrite(seq, ok, onOk));
          } else if (r === true) {
            finishClipWrite(seq, true, onOk);
          } else if (r === false) {
            finishClipWrite(seq, false, onOk);
          } else {
            // Void legacy hook (undefined): cannot confirm whether write succeeded or was refused, so update
            // lastClipboardText without blindly dropping secretCopied (secret_off still checks now === s).
            state.lastClipboardText = s;
          }
        } catch (e) {
          finishClipWrite(seq, false, onOk);
        }
      } else {
        // No host clipboardSet hook installed: nothing wrote to the browser clipboard, so do not drop secretCopied.
        clipWriteAttempt--;
        state.lastClipboardText = s;
      }
    },
    // Words put on the clipboard, the browser's answer told to `web_clipboard_set_done(id, ok)` as its write settles
    // (@hostapi.clipboard_set_then). The write starts here, at once, within the press that asked for it (Safari and
    // WebKit views refuse a write begun after the user's gesture has passed); its answer never comes before this
    // returns, so the app is told between frames as it is on every page. False with no Clipboard API, a write refused
    // or thrown; what the page last copied (lastClipboardText) changes only with a write taken.
    mb_web_clipboard_set_then(sPtr, sLen, id) {
      const H = host();
      const s = rt.readUtf8(sPtr, sLen);
      clipWriteAttempt++;
      const seq = ++clipWriteSeq;
      clipInFlight.add(seq);
      let p;
      try {
        if (H && H.clipboardSetThen) {
          p = Promise.resolve(H.clipboardSetThen(s));
        } else {
          const nav = typeof navigator !== "undefined" ? navigator : null;
          const w = nav && nav.clipboard && nav.clipboard.writeText ? nav.clipboard.writeText(s) : null;
          p = w ? Promise.resolve(w).then(() => true) : Promise.resolve(false);
        }
      } catch (e) {
        p = Promise.resolve(false);
      }
      p.then((ok) => !!ok, () => false).then((ok) => {
        finishClipWrite(seq, ok, () => {
          secretCopied = null;
          secretSeq = 0;
          secretClearPending = false;
          state.lastClipboardText = s;
        });
        const exp = wasm();
        if (id > 0 && exp && exp.web_clipboard_set_done) exp.web_clipboard_set_done(id | 0, ok ? 1 : 0);
      });
    },
    // A secret put on the clipboard (@hostapi.clipboard_set_secret_then): confirms the browser write itself and never
    // caches the secret in `state.lastClipboardText`. Timed auto-clear (`clearMs > 0`) is best-effort on Web because
    // the browser Clipboard API has no OS-enforced expiry or atomic compare-and-clear against external apps;
    // `secretCopied` is retained privately for `mb_web_clipboard_secret_off`. Starts synchronously inside the user gesture.
    mb_web_clipboard_secret_then(sPtr, sLen, clearMs, id) {
      const H = host();
      const s = rt.readUtf8(sPtr, sLen);
      clipWriteAttempt++;
      const seq = ++clipWriteSeq;
      clipInFlight.add(seq);
      let p;
      try {
        if (H && H.clipboardSetThen) {
          p = Promise.resolve(H.clipboardSetThen(s));
        } else {
          const nav = typeof navigator !== "undefined" ? navigator : null;
          const w = nav && nav.clipboard && nav.clipboard.writeText ? nav.clipboard.writeText(s) : null;
          p = w ? Promise.resolve(w).then(() => true) : Promise.resolve(false);
        }
      } catch (e) {
        p = Promise.resolve(false);
      }
      p.then((ok) => !!ok, () => false).then((ok) => {
        if (ok && state.lastClipboardText === s) state.lastClipboardText = "";
        finishClipWrite(seq, ok, () => {
          secretCopied = clearMs > 0 ? s : null;
          secretSeq = clearMs > 0 ? seq : 0;
          secretClearPending = false;
        });
        const exp = wasm();
        if (id > 0 && exp && exp.web_clipboard_set_done) exp.web_clipboard_set_done(id | 0, ok ? 1 : 0);
      });
    },
    // Best-effort clear of the last timed secret copied via `mb_web_clipboard_secret_then`: only clears when
    // `readText()` is available, succeeds, still matches `s`, and no registered page clipboard write has started,
    // settled, or remained in-flight since `expectedSeq`. If a newer page write is in-flight when expiry fires, defers
    // via `secretClearPending` so a refused newer write still retries clearing this secret. Transient read/write
    // failures retain `secretCopied` and arm a one-shot window focus retry.
    mb_web_clipboard_secret_off() {
      const H = host();
      const s = secretCopied;
      const expectedSeq = secretSeq;
      if (!s || !expectedSeq) return;
      if (hasNewerClipInFlight(expectedSeq)) {
        secretClearPending = true;
        return;
      }
      try {
        if (H && H.clipboardSecretOff) {
          secretCopied = null;
          secretSeq = 0;
          secretClearPending = false;
          H.clipboardSecretOff(s);
          return;
        }
        const nav = typeof navigator !== "undefined" ? navigator : null;
        const cl = nav && nav.clipboard ? nav.clipboard : null;
        if (!cl || !cl.writeText || !cl.readText) return;
        const attemptBeforeRead = clipWriteAttempt;
        Promise.resolve(cl.readText()).then(
          (now) => {
            if (secretSeq !== expectedSeq || clipSettledSeq !== expectedSeq) return;
            if (hasNewerClipInFlight(expectedSeq)) {
              secretClearPending = true;
              return;
            }
            if (clipWriteAttempt !== attemptBeforeRead) {
              // A page write ran while readText() was pending (e.g. mb_web_cl_set or a refused async write):
              // discard the stale readText() value and re-verify against fresh clipboard state once.
              bridge.mb_web_clipboard_secret_off();
              return;
            }
            secretCopied = null;
            secretSeq = 0;
            secretClearPending = false;
            if (now === s) {
              if (state.lastClipboardText === s) state.lastClipboardText = "";
              return Promise.resolve(cl.writeText("")).then(
                () => {},
                () => {
                  if (clipSettledSeq === expectedSeq) {
                    secretCopied = s;
                    secretSeq = expectedSeq;
                    secretClearPending = true;
                    if (!hasNewerClipInFlight(expectedSeq)) armSecretRetryOnFocus();
                  }
                },
              );
            }
          },
          () => {
            if (secretSeq === expectedSeq && clipSettledSeq === expectedSeq) {
              secretClearPending = true;
              if (!hasNewerClipInFlight(expectedSeq)) armSecretRetryOnFocus();
            }
          },
        );
      } catch (e) {
        if (secretSeq === expectedSeq && clipSettledSeq === expectedSeq) {
          secretClearPending = true;
          if (!hasNewerClipInFlight(expectedSeq)) armSecretRetryOnFocus();
        }
      }
    },
    mb_web_clipboard_set_html_then(textPtr, textLen, htmlPtr, htmlLen, id) {
      const H = host();
      const text = rt.readUtf8(textPtr, textLen);
      const html = rt.readUtf8(htmlPtr, htmlLen);
      const hasText = text.length > 0;
      const hasHtml = html.length > 0;
      clipWriteAttempt++;
      const seq = ++clipWriteSeq;
      clipInFlight.add(seq);
      let p;
      try {
        if (!hasText && !hasHtml) {
          p = Promise.resolve(false);
        } else if (H && H.clipboardSetHtmlThen) {
          p = Promise.resolve(H.clipboardSetHtmlThen(text, html));
        } else {
          const nav = typeof navigator !== "undefined" ? navigator : null;
          const cl = nav && nav.clipboard ? nav.clipboard : null;
          if (!cl) {
            p = Promise.resolve(false);
          } else if (hasHtml && cl.write && typeof ClipboardItem !== "undefined") {
            const items = { "text/html": new Blob([html], { type: "text/html" }) };
            if (hasText) items["text/plain"] = new Blob([text], { type: "text/plain" });
            p = Promise.resolve(cl.write([new ClipboardItem(items)])).then(() => true, () => false);
          } else if (hasText && cl.writeText) {
            p = Promise.resolve(cl.writeText(text)).then(() => true, () => false);
          } else {
            p = Promise.resolve(false);
          }
        }
      } catch (e) {
        p = Promise.resolve(false);
      }
      p.then((ok) => !!ok, () => false).then((ok) => {
        finishClipWrite(seq, ok, () => {
          secretCopied = null;
          secretSeq = 0;
          secretClearPending = false;
          if (hasText) state.lastClipboardText = text;
        });
        if ((id | 0) !== 0) {
          const exp = wasm();
          if (exp && exp.web_clipboard_set_done) exp.web_clipboard_set_done(id | 0, ok ? 1 : 0);
        }
      });
    },
    // A picture put on the clipboard, the browser's answer told to `web_clipboard_set_done(id, ok)` as its write settles
    // (@hostapi.clipboard_set_image_then). Begun at once, within the press that asked for it. False with no bytes, no
    // `navigator.clipboard.write` / `ClipboardItem`, a write refused or thrown, or (without the page's host's own
    // `clipboardImageThen`, which turns other pictures into PNG) bytes that are not a PNG.
    mb_web_clipboard_image_then(dataPtr, dataLen, id) {
      const H = host();
      const bytes = u8Slice(dataPtr, dataLen);
      clipWriteAttempt++;
      const seq = ++clipWriteSeq;
      clipInFlight.add(seq);
      let p;
      try {
        if (!bytes.length) {
          p = Promise.resolve(false);
        } else if (H && H.clipboardImageThen) {
          p = Promise.resolve(H.clipboardImageThen(bytes));
        } else {
          const nav = typeof navigator !== "undefined" ? navigator : null;
          const cl = nav && nav.clipboard ? nav.clipboard : null;
          const isPng = bytes.length >= 8 && bytes[0] === 0x89 && bytes[1] === 0x50 && bytes[2] === 0x4e &&
            bytes[3] === 0x47 && bytes[4] === 0x0d && bytes[5] === 0x0a && bytes[6] === 0x1a && bytes[7] === 0x0a;
          if (cl && cl.write && typeof ClipboardItem !== "undefined" && isPng) {
            const item = new ClipboardItem({ "image/png": new Blob([bytes], { type: "image/png" }) });
            p = Promise.resolve(cl.write([item])).then(() => true, () => false);
          } else {
            p = Promise.resolve(false);
          }
        }
      } catch (e) {
        p = Promise.resolve(false);
      }
      p.then((ok) => ok === true, () => false).then((ok) => {
        finishClipWrite(seq, ok, () => {
          secretCopied = null;
          secretSeq = 0;
          secretClearPending = false;
        });
        if ((id | 0) !== 0) {
          const exp = wasm();
          if (exp && exp.web_clipboard_set_done) exp.web_clipboard_set_done(id | 0, ok ? 1 : 0);
        }
      });
    },
    // Deferred picture write begun synchronously inside a user gesture (@hostapi.clipboard_begin_image_then).
    // Returns a positive request id when `navigator.clipboard.write([new ClipboardItem({ 'image/png': blobPromise })])`
    // has been started, or 0 when unavailable / synchronously throwing (no `web_clipboard_set_done` fired).
    mb_web_clipboard_image_begin(waitId) {
      if (dead) return 0;
      const id = waitId | 0;
      const H = host();
      clipWriteAttempt++;
      const seq = ++clipWriteSeq;
      clipInFlight.add(seq);
      let settled = false;
      const settle = (ok, notifyWasm) => {
        if (settled) return;
        settled = true;
        finishClipWrite(seq, ok === true, () => {
          secretCopied = null;
          secretSeq = 0;
          secretClearPending = false;
        });
        if (notifyWasm && id !== 0 && !dead) {
          const exp = wasm();
          if (exp && exp.web_clipboard_set_done) exp.web_clipboard_set_done(id, ok === true ? 1 : 0);
        }
      };
      const reqId = (nextBridgeClipImageReq = nextBridgeClipImageReq >= 0x3fffffff ? 1 : nextBridgeClipImageReq + 1);
      if (H && typeof H.clipboardImageBegin === "function") {
        let hostReq = 0;
        try {
          hostReq = H.clipboardImageBegin((ok) => {
            clipImagePending.delete(reqId);
            settle(ok === true, true);
          }) | 0;
        } catch (e) {
          hostReq = 0;
        }
        if (hostReq <= 0) {
          settle(false, false);
          return 0;
        }
        if (!settled) {
          clipImagePending.set(reqId, { kind: "host", hostReq, settle });
        }
        return reqId;
      }
      let cl = null;
      let Item = null;
      try {
        const nav = typeof navigator !== "undefined" ? navigator : null;
        cl = nav && nav.clipboard ? nav.clipboard : null;
        Item = typeof ClipboardItem !== "undefined" ? ClipboardItem : null;
      } catch (e) {
        cl = null;
        Item = null;
      }
      if (!cl || !cl.write || !Item) {
        settle(false, false);
        return 0;
      }
      let resolveBlob, rejectBlob;
      const blobPromise = new Promise((res, rej) => { resolveBlob = res; rejectBlob = rej; });
      blobPromise.catch(() => {});
      let writePromise;
      try {
        writePromise = cl.write([new Item({ "image/png": blobPromise })]);
      } catch (e) {
        rejectBlob(e);
        settle(false, false);
        return 0;
      }
      const entry = { kind: "direct", resolveBlob, rejectBlob, blobSettled: false, cancelled: false, settle };
      clipImagePending.set(reqId, entry);
      const rejectUnsettled = (reason) => {
        if (!entry.blobSettled) {
          entry.blobSettled = true;
          entry.rejectBlob(new Error(reason));
        }
      };
      Promise.resolve(writePromise).then(
        () => {
          clipImagePending.delete(reqId);
          rejectUnsettled("write settled early");
          if (!entry.cancelled) settle(true, true);
        },
        () => {
          clipImagePending.delete(reqId);
          rejectUnsettled("write rejected");
          if (!entry.cancelled) settle(false, true);
        },
      );
      return reqId;
    },
    mb_web_clipboard_image_finish(reqId, dataPtr, dataLen) {
      if (dead) return;
      const id = reqId | 0;
      const entry = clipImagePending.get(id);
      if (!entry) return;
      const bytes = u8Slice(dataPtr, dataLen);
      if (entry.kind === "host") {
        const H = host();
        if (H && typeof H.stopped === "function" && H.stopped()) {
          clipImagePending.delete(id);
          entry.settle(false, false);
          return;
        }
        if (H && typeof H.clipboardImageFinish === "function") {
          H.clipboardImageFinish(entry.hostReq, bytes);
        }
        return;
      }
      if (entry.cancelled || entry.blobSettled) return;
      entry.blobSettled = true;
      const isPng = bytes.length >= 8 && bytes[0] === 0x89 && bytes[1] === 0x50 && bytes[2] === 0x4e &&
        bytes[3] === 0x47 && bytes[4] === 0x0d && bytes[5] === 0x0a && bytes[6] === 0x1a && bytes[7] === 0x0a;
      if (isPng) {
        entry.resolveBlob(new Blob([bytes], { type: "image/png" }));
      } else {
        entry.rejectBlob(new Error("empty or non-png image"));
      }
    },
    mb_web_clipboard_image_cancel(reqId) {
      if (dead) return;
      const id = reqId | 0;
      const entry = clipImagePending.get(id);
      if (!entry) return;
      clipImagePending.delete(id);
      if (entry.kind === "host") {
        const H = host();
        if (H && typeof H.clipboardImageCancel === "function") {
          H.clipboardImageCancel(entry.hostReq);
        }
        entry.settle(false, false);
        return;
      }
      entry.cancelled = true;
      if (!entry.blobSettled) {
        entry.blobSettled = true;
        entry.rejectBlob(new Error("cancelled"));
      }
      entry.settle(false, false);
    },
    mb_web_cl_read() {
      const H = host();
      return H && H.clipRead ? (H.clipRead() | 0) : 0;
    },
    mb_web_cl_state(id) {
      const H = host();
      return H && H.clipState ? (H.clipState(id | 0) | 0) : -1;
    },
    mb_web_cl_picture(id) {
      const H = host();
      return H && H.clipPicture ? (H.clipPicture(id | 0) | 0) : 0;
    },
    mb_web_cl_text(id) {
      const H = host();
      return rt.mkCStr(H && H.clipText ? H.clipText(id | 0) : "");
    },
    mb_web_cl_html(id) {
      const H = host();
      return rt.mkCStr(H && H.clipHtml ? H.clipHtml(id | 0) : "");
    },
    mb_web_cl_png(id) {
      const H = host();
      return allocRawBytes(H && H.clipPng ? H.clipPng(id | 0) : new Uint8Array(0));
    },
    mb_web_cl_files(id) {
      const H = host();
      return H && H.clipFiles ? (H.clipFiles(id | 0) | 0) : 0;
    },
    mb_web_cl_file_name(id, i) {
      const H = host();
      return rt.mkCStr(H && H.clipFileName ? H.clipFileName(id | 0, i | 0) : "");
    },
    mb_web_cl_file(id, i) {
      const H = host();
      return allocRawBytes(H && H.clipFile ? H.clipFile(id | 0, i | 0) : new Uint8Array(0));
    },
    mb_web_cl_end(id) {
      const H = host();
      if (H && H.clipEnd) H.clipEnd(id | 0);
    },
    mb_web_cl_set(textPtr, textLen, pngPtr, pngLen, labelPtr, labelLen) {
      const H = host();
      const text = rt.readUtf8(textPtr, textLen);
      const png = u8Slice(pngPtr, pngLen);
      const label = rt.readUtf8(labelPtr, labelLen);
      clipWriteAttempt++;
      const seq = ++clipWriteSeq;
      const onOk = () => {
        secretCopied = null;
        secretSeq = 0;
        secretClearPending = false;
        if (text) state.lastClipboardText = text;
      };
      if (H && H.clipSet) {
        try {
          const r = H.clipSet(text, png, label);
          if (r && typeof r.then === "function") {
            clipInFlight.add(seq);
            Promise.resolve(r).then((v) => v !== false, () => false).then((ok) => finishClipWrite(seq, ok, onOk));
          } else if (r === true) {
            finishClipWrite(seq, true, onOk);
          } else if (r === false) {
            finishClipWrite(seq, false, onOk);
          } else if (text) {
            state.lastClipboardText = text;
          }
        } catch (e) {
          finishClipWrite(seq, false, onOk);
        }
      } else {
        // No host clipSet hook installed: nothing wrote to the browser clipboard, so do not drop secretCopied.
        clipWriteAttempt--;
        if (text) state.lastClipboardText = text;
      }
    },

    // File picker
    mb_web_pk_start(kind) {
      const H = host();
      return H && H.pickStart ? (H.pickStart(kind | 0) | 0) : 0;
    },
    mb_web_pk_state(id) {
      const H = host();
      return H && H.pickState ? (H.pickState(id | 0) | 0) : -1;
    },
    mb_web_pk_count(id) {
      const H = host();
      return H && H.pickCount ? (H.pickCount(id | 0) | 0) : 0;
    },
    mb_web_pk_name(id, i) {
      const H = host();
      return rt.mkCStr(H && H.pickName ? H.pickName(id | 0, i | 0) : "");
    },
    mb_web_pk_bytes(id, i) {
      const H = host();
      return allocRawBytes(H && H.pickBytes ? H.pickBytes(id | 0, i | 0) : new Uint8Array(0));
    },
    mb_web_pk_info(id, i) {
      const H = host();
      return rt.mkCStr(H && H.pickInfo ? H.pickInfo(id | 0, i | 0) : "");
    },
    mb_web_pk_end(id) {
      const H = host();
      if (H && H.pickEnd) H.pickEnd(id | 0);
    },
    mb_web_pk_release(file) {
      const H = host();
      if (H && H.pickRelease) H.pickRelease(file | 0);
    },
    mb_web_set_drop_inline_limit(bytes) {
      const H = host();
      if (H && H.setDropInlineLimit) H.setDropInlineLimit(bytes | 0);
    },

    // Keep / download / save & share
    mb_web_kp_begin(namePtr, nameLen, mimePtr, mimeLen, way) {
      const H = host();
      return H && H.keepBegin
        ? (H.keepBegin(rt.readUtf8(namePtr, nameLen), rt.readUtf8(mimePtr, mimeLen), way | 0) | 0)
        : 0;
    },
    mb_web_kp_append(id, dataPtr, dataLen) {
      const H = host();
      return H && H.keepAppend ? (H.keepAppend(id | 0, u8Slice(dataPtr, dataLen)) | 0) : 0;
    },
    mb_web_kp_finish(id) {
      const H = host();
      if (H && H.keepFinish) H.keepFinish(id | 0);
    },
    mb_web_kp_state(id) {
      const H = host();
      return H && H.keepState ? (H.keepState(id | 0) | 0) : 3;
    },
    mb_web_kp_where(id) {
      const H = host();
      return rt.mkCStr(H && H.keepWhere ? H.keepWhere(id | 0) : "");
    },
    mb_web_kp_end(id) {
      const H = host();
      if (H && H.keepEnd) H.keepEnd(id | 0);
    },
    // `hostapi::store_read` / `store_write`: the page's `localStorage`, each name behind "invar:" (a page round the app may
    // store things of its own), each byte a character. Every use is in a `try`: where the person allows the site no
    // storage the getter itself throws, and a store that is full throws on the write and leaves what was there.
    mb_web_store_read(namePtr, nameLen) {
      const name = "invar:" + rt.readUtf8(namePtr, nameLen);
      let words = null;
      try { words = localStorage.getItem(name); } catch {}
      if (words === null) {
        lastBytesLen = -1;
        return 0n;
      }
      const data = new Uint8Array(words.length);
      for (let i = 0; i < data.length; i++) data[i] = words.charCodeAt(i);
      return allocRawBytes(data);
    },
    mb_web_store_write(namePtr, nameLen, dataPtr, dataLen) {
      const name = "invar:" + rt.readUtf8(namePtr, nameLen);
      try {
        if (dataLen >= 0n) {
          const data = u8Slice(dataPtr, dataLen);
          let words = "";
          for (let i = 0; i < data.length; i += 8192) words += String.fromCharCode(...data.subarray(i, i + 8192));
          localStorage.setItem(name, words);
        } else if (name.endsWith("/")) {
          for (const k of Object.keys(localStorage)) if (k.startsWith(name)) localStorage.removeItem(k);
        } else {
          localStorage.removeItem(name);
        }
        return 1;
      } catch {
        return 0;
      }
    },
    mb_web_save_file(namePtr, nameLen, dataPtr, dataLen) {
      const name = rt.readUtf8(namePtr, nameLen);
      const data = u8Slice(dataPtr, dataLen);
      const H = host();
      if (H && H.saveFile) return H.saveFile(name, data) ? 1 : 0;
      return triggerDownload(name, data) ? 1 : 0;
    },
    mb_web_sh_begin(namePtr, nameLen, mimePtr, mimeLen) {
      if (!canShareFile()) return 0;
      const name = rt.readUtf8(namePtr, nameLen);
      if (!name) return 0;
      const safeName = name.split(/[\\/]/).pop().replace(/[\0\r\n]/g, "_") || "file";
      const type = rt.readUtf8(mimePtr, mimeLen) || "application/octet-stream";
      try {
        const probe = new File([], safeName, { type });
        if (navigator.canShare && !navigator.canShare({ files: [probe] })) return 0;
        const id = ++nextShareId;
        shareStreams.set(id, { name, safeName, type, parts: [] });
        return id;
      } catch {
        return 0;
      }
    },
    mb_web_sh_append(id, dataPtr, dataLen) {
      const stream = shareStreams.get(id);
      if (!stream) return 0;
      try {
        stream.parts.push(new Blob([u8Slice(dataPtr, dataLen)]));
        return 1;
      } catch {
        shareStreams.delete(id);
        return 0;
      }
    },
    mb_web_sh_finish(id) {
      const stream = shareStreams.get(id);
      if (!stream) return 0;
      shareStreams.delete(id);
      if (!canShareFile()) return 0;
      const { name, safeName, type, parts } = stream;
      try {
        const payload = { files: [new File(parts, safeName, { type })] };
        if (navigator.canShare && !navigator.canShare(payload)) return 0;
        return sendShare(payload, name);
      } catch {
        return 0;
      }
    },
    mb_web_sh_end(id) { shareStreams.delete(id); },
    mb_web_share(textPtr, textLen, namePtr, nameLen, mimePtr, mimeLen, dataPtr, dataLen) {
      if (typeof navigator === "undefined" || typeof navigator.share !== "function") return 0;
      const text = rt.readUtf8(textPtr, textLen);
      const name = rt.readUtf8(namePtr, nameLen);
      const mime = rt.readUtf8(mimePtr, mimeLen);
      const data = u8Slice(dataPtr, dataLen);
      const payload = {};
      if (text) payload.text = text;
      const wantsFile = name.length > 0 || data.length > 0;
      if (wantsFile) {
        if (typeof File === "undefined") return 0;
        try {
          const f = new File([data], name || "file", { type: mime || "application/octet-stream" });
          if (navigator.canShare && !navigator.canShare({ files: [f] })) return 0;
          payload.files = [f];
        } catch {
          return 0;
        }
      }
      if (!payload.text && !payload.files) return 0;
      if (navigator.userActivation && navigator.userActivation.isActive === false) return 0;
      return sendShare(payload, name);
    },
    mb_web_shared_in() {
      const s = globalThis.__mbshare;
      const v = s && s.take ? s.take() : "";
      return rt.mkCStr(typeof v === "string" ? v : "");
    },
    mb_web_shared_in_file(i) {
      const s = globalThis.__mbshare;
      const v = s && s.file ? s.file(i | 0) : new Uint8Array(0);
      return allocRawBytes(v);
    },

    // Charset decoding (TextDecoder)
    mb_web_cs_known(csPtr, csLen) {
      try {
        new TextDecoder(rt.readUtf8(csPtr, csLen));
        return 1;
      } catch {
        return 0;
      }
    },
    mb_web_cs_decode(dataPtr, dataLen, csPtr, csLen) {
      try {
        const dec = new TextDecoder(rt.readUtf8(csPtr, csLen));
        return rt.mkCStr(dec.decode(u8Slice(dataPtr, dataLen)));
      } catch {
        return rt.mkCStr("");
      }
    },

    // WebAuthn / Passkeys
    mb_web_wa_able() {
      return typeof navigator !== "undefined" && !!navigator.credentials && typeof PublicKeyCredential !== "undefined" ? 1 : 0;
    },
    mb_web_wa_get(askPtr, askLen) {
      if (typeof navigator === "undefined" || !navigator.credentials || typeof PublicKeyCredential === "undefined") {
        return 0;
      }
      const askStr = rt.readUtf8(askPtr, askLen);
      const id = waNextId++;
      const slot = { done: false, out: "" };
      waSlots.set(id, slot);
      const finish = (obj) => {
        slot.done = true;
        slot.out = JSON.stringify(obj);
        const H = host();
        if (H && H.requestFrame) H.requestFrame();
      };
      (async () => {
        try {
          const req = JSON.parse(askStr);
          const pk = req.publicKey || req;
          const opts = { ...pk };
          if (typeof opts.challenge === "string") opts.challenge = b64urlToU8(opts.challenge);
          if (Array.isArray(opts.allowCredentials)) {
            opts.allowCredentials = opts.allowCredentials.map((c) => ({
              ...c,
              id: typeof c.id === "string" ? b64urlToU8(c.id) : c.id,
            }));
          }
          const cred = await navigator.credentials.get({ publicKey: opts });
          if (!cred) {
            finish({ error: "cancelled" });
            return;
          }
          const resp = cred.response;
          finish({
            id: cred.id,
            rawId: u8ToB64url(cred.rawId),
            type: cred.type,
            response: {
              clientDataJSON: u8ToB64url(resp.clientDataJSON),
              authenticatorData: resp.authenticatorData ? u8ToB64url(resp.authenticatorData) : "",
              signature: resp.signature ? u8ToB64url(resp.signature) : "",
              userHandle: resp.userHandle ? u8ToB64url(resp.userHandle) : "",
            },
          });
        } catch (err) {
          finish({ error: String(err && err.message ? err.message : err) });
        }
      })();
      return id | 0;
    },
    mb_web_wa_out(id) {
      const slot = waSlots.get(id | 0);
      return rt.mkCStr(slot && slot.done ? slot.out : "");
    },
    mb_web_wa_end(id) {
      waSlots.delete(id | 0);
    },

    // Streaming HTTP
    mb_web_http_open(id, methodPtr, methodLen, urlPtr, urlLen, headersPtr, headersLen, bodyPtr, bodyLen) {
      return httpOpen(
        id | 0,
        rt.readUtf8(methodPtr, methodLen),
        rt.readUtf8(urlPtr, urlLen),
        rt.readUtf8(headersPtr, headersLen),
        u8Slice(bodyPtr, bodyLen),
        0,
      ) | 0;
    },
    mb_web_http_open_opts(id, methodPtr, methodLen, urlPtr, urlLen, headersPtr, headersLen, bodyPtr, bodyLen, flags) {
      return httpOpen(
        id | 0,
        rt.readUtf8(methodPtr, methodLen),
        rt.readUtf8(urlPtr, urlLen),
        rt.readUtf8(headersPtr, headersLen),
        u8Slice(bodyPtr, bodyLen),
        flags,
      ) | 0;
    },
    mb_web_http_cancel(id) {
      httpCancel(id | 0);
    },

    // WebSocket
    mb_web_ws_open(id, urlPtr, urlLen, protocolsPtr, protocolsLen) {
      return wsOpen(id | 0, rt.readUtf8(urlPtr, urlLen), rt.readUtf8(protocolsPtr, protocolsLen));
    },
    mb_web_ws_send_bin(id, dataPtr, dataLen) {
      return wsSend(id | 0, u8Slice(dataPtr, dataLen));
    },
    mb_web_ws_send_text(id, textPtr, textLen) {
      return wsSend(id | 0, wsTextDecoder.decode(u8Slice(textPtr, textLen)));
    },
    mb_web_ws_close(id, code, reasonPtr, reasonLen) {
      wsClose(id | 0, code | 0, wsTextDecoder.decode(u8Slice(reasonPtr, reasonLen)));
    },

    // External posts
    mb_web_post_take() {
      const H = host();
      return H && H.postTake ? (H.postTake() | 0) : 0;
    },
    mb_web_post_peek_bytes() {
      const H = host();
      return H && H.postPeekBytes ? (H.postPeekBytes() | 0) : -1;
    },
    mb_web_post_next() {
      const H = host();
      return rt.mkCStr(H && H.postNext ? H.postNext() : "");
    },
    mb_web_post_json() {
      const H = host();
      return rt.mkCStr(H && H.postJson ? H.postJson() : "");
    },
    mb_web_post_bytes() {
      const H = host();
      return allocRawBytes(H && H.postBytes ? H.postBytes() : new Uint8Array(0));
    },
    mb_web_post_drop(chPtr, chLen) {
      const H = host();
      if (H && H.postDrop) {
        H.postDrop(wsTextDecoder.decode(u8Slice(chPtr, chLen)));
        return 1;
      }
      return 0;
    },

    // Device & notifications
    mb_web_keep_awake(on) {
      const H = host();
      state.keepAwake = !!on;
      if (H && H.keepAwake) H.keepAwake(!!on);
    },
    mb_web_key_catch(on) {
      const H = host();
      if (H && H.keyCatch) H.keyCatch(on | 0);
    },
    mb_web_ime_inset() {
      const H = host();
      return H && H.imeInset ? H.imeInset() : 0;
    },
    mb_web_ime_action(k) {
      const H = host();
      if (H && H.imeAction) H.imeAction(k | 0);
    },
    mb_web_ime_let_go() {
      const H = host();
      if (H && H.imeLetGo) H.imeLetGo();
    },
    mb_web_haptic(k) {
      const H = host();
      if (H && H.haptic) H.haptic(k | 0);
    },
    mb_web_nt_show(chP, chL, tagP, tagL, titleP, titleL, bodyP, bodyL, opensP, opensL, silent) {
      const H = host();
      if (H && H.noticeShow) {
        H.noticeShow(
          rt.readUtf8(chP, chL),
          rt.readUtf8(tagP, tagL),
          rt.readUtf8(titleP, titleL),
          rt.readUtf8(bodyP, bodyL),
          rt.readUtf8(opensP, opensL),
          !!silent,
        );
      }
    },
    mb_web_nt_cancel(tagP, tagL) {
      const H = host();
      if (H && H.noticeCancel) H.noticeCancel(rt.readUtf8(tagP, tagL));
    },
    mb_web_nt_state(what) {
      const H = host();
      return H && H.noticeState ? (H.noticeState(what | 0) | 0) : 0;
    },
    mb_web_nt_text(what) {
      const H = host();
      return rt.mkCStr(H && H.noticeText ? H.noticeText(what | 0) : "");
    },

    // Native views (iframe / video / canvas / site bridge)
    mb_web_view_open(kind, argPtr, argLen) {
      const H = host();
      return H && H.viewOpen ? (H.viewOpen(kind | 0, rt.readUtf8(argPtr, argLen)) | 0) : 0;
    },
    mb_web_view_place(id, x, y, w, h, cx0, cy0, cx1, cy1, r0, r1, r2, r3, shown) {
      const H = host();
      if (H && H.viewPlace) {
        H.viewPlace(id | 0, x, y, w, h, cx0, cy0, cx1, cy1, !!shown, r0, r1, r2, r3);
      }
    },
    mb_web_view_close(id) {
      const H = host();
      if (H && H.viewClose) H.viewClose(id | 0);
    },
    mb_web_view_control(id, op, value) {
      if ((op | 0) === 42) return;
      const H = host();
      if (H && H.viewControl) H.viewControl(id | 0, op | 0, value);
    },
    mb_web_view_info(id, outPtr) {
      const H = host();
      if (!H || !H.viewInfo) return -1;
      return H.viewInfo(id | 0, f64View(outPtr, 10)) | 0;
    },
    mb_web_view_read_next(id, outPtr) {
      const H = host();
      if (!H || !H.viewReadNext) return 0;
      return H.viewReadNext(id | 0, f64View(outPtr, 4)) | 0;
    },
    mb_web_view_read_answer(id, req, dataPtr, dataLen, total, more) {
      const H = host();
      if (H && H.viewReadAnswer) {
        H.viewReadAnswer(id | 0, req | 0, u8Slice(dataPtr, dataLen), total, !!more);
      }
    },
    mb_web_view_site_next(id) {
      const H = host();
      return rt.mkCStr((H && H.viewSiteNext ? H.viewSiteNext(id | 0) : "") || "");
    },
    mb_web_view_site_body(id, req) {
      const H = host();
      return allocRawBytes(H && H.viewSiteBody ? H.viewSiteBody(id | 0, req | 0) : new Uint8Array(0));
    },
    mb_web_view_site_head(id, req, status, headersPtr, headersLen) {
      const H = host();
      if (H && H.viewSiteHead) H.viewSiteHead(id | 0, req | 0, status | 0, rt.readUtf8(headersPtr, headersLen));
    },
    mb_web_view_site_chunk(id, req, dataPtr, dataLen) {
      const H = host();
      if (H && H.viewSiteChunk) H.viewSiteChunk(id | 0, req | 0, u8Slice(dataPtr, dataLen));
    },
    mb_web_view_site_end(id, req, errPtr, errLen) {
      const H = host();
      if (H && H.viewSiteEnd) H.viewSiteEnd(id | 0, req | 0, rt.readUtf8(errPtr, errLen));
    },
    mb_web_view_site_state(id) {
      const H = host();
      return rt.mkCStr((H && H.viewSiteState ? H.viewSiteState(id | 0) : "") || "");
    },
    mb_web_view_site_load(id, pathPtr, pathLen) {
      const H = host();
      if (H && H.viewSiteLoad) H.viewSiteLoad(id | 0, rt.readUtf8(pathPtr, pathLen));
    },
    mb_web_view_tell(id, what, textPtr, textLen) {
      if ((what | 0) === 17) return; // browser_snapshot unsupported on Web (browser_caps bit 512 unset)
      const H = host();
      if (H && H.viewTell) H.viewTell(id | 0, what | 0, rt.readUtf8(textPtr, textLen));
    },
    mb_web_view_text(id, what) {
      const H = host();
      return rt.mkCStr((H && H.viewText ? H.viewText(id | 0, what | 0) : "") || "");
    },
    mb_web_view_still(id) {
      const H = host();
      return allocRawBytes(H && H.viewStill ? H.viewStill(id | 0) : new Uint8Array(0));
    },
    mb_web_view_luma(id, outDimsPtr) {
      const H = host();
      const got = H && H.viewLuma ? H.viewLuma(id | 0) : null;
      const ptr = allocRawBytes(got ? got.data : new Uint8Array(0));
      // (the memory looked up after the bytes are allocated: it may have grown, its old buffer let go of)
      const out = new Int32Array(rt.getMemory().buffer, Number(outDimsPtr), 2);
      out[0] = got ? got.w : 0;
      out[1] = got ? got.h : 0;
      return ptr;
    },

    // Streaming media (WebCodecs / MediaSource / WebAudio)
    mb_web_st_open() {
      const H = host();
      return H && H.streamOpen ? (H.streamOpen() | 0) : 0;
    },
    mb_web_st_bind_video(id, namePtr, nameLen) {
      const el = globalThis.document?.getElementById(rt.readUtf8(namePtr, nameLen));
      return el && host()?.streamBindVideo?.(id | 0, el) ? 1 : 0;
    },
    mb_web_st_unbind_video(id) {
      host()?.streamUnbindVideo?.(id | 0);
    },
    mb_web_st_h264(id, avccPtr, avccLen, w, h) {
      const H = host();
      if (H && H.streamH264) H.streamH264(id | 0, u8Slice(avccPtr, avccLen), w | 0, h | 0);
    },
    mb_web_st_hevc(id, hvccPtr, hvccLen, w, h) {
      const H = host();
      const data = u8Slice(hvccPtr, hvccLen);
      if (H && H.streamHevc) H.streamHevc(id | 0, data, w | 0, h | 0);
      else if (H && H.streamCodec) H.streamCodec(id | 0, "hevc", data);
    },
    mb_web_st_av1(id, av1cPtr, av1cLen, w, h) {
      const H = host();
      const data = u8Slice(av1cPtr, av1cLen);
      if (H && H.streamAv1) H.streamAv1(id | 0, data, w | 0, h | 0);
      else if (H && H.streamCodec) H.streamCodec(id | 0, "av1", data);
    },
    mb_web_st_frame(id, dataPtr, dataLen, key, ts) {
      const H = host();
      if (H && H.streamFrame) H.streamFrame(id | 0, u8Slice(dataPtr, dataLen), key | 0, ts);
    },
    mb_web_st_jpeg(id, dataPtr, dataLen, ts) {
      const H = host();
      if (H && H.streamJpeg) H.streamJpeg(id | 0, u8Slice(dataPtr, dataLen), ts);
    },
    mb_web_st_next(id) {
      const H = host();
      return rt.mkCStr((H && H.streamNext ? H.streamNext(id | 0) : "") || "");
    },
    mb_web_st_show(id, ts) {
      const H = host();
      if (H && H.streamShow) H.streamShow(id | 0, ts);
    },
    mb_web_st_close(id) {
      const H = host();
      if (H && H.streamClose) H.streamClose(id | 0);
      const a = audioStreams.get(id | 0);
      if (a && a.ctx) {
        try { a.ctx.close(); } catch {}
      }
      audioStreams.delete(id | 0);
    },
    mb_web_st_h264_here() {
      const H = host();
      return H && H.h264Here ? (H.h264Here() | 0) : (typeof VideoDecoder !== "undefined" ? 1 : 0);
    },
    mb_web_st_h265_here() {
      const H = host();
      return H && H.h265Here ? (H.h265Here() | 0) : 0;
    },
    mb_web_st_av1_here() {
      const H = host();
      return H && H.av1Here ? (H.av1Here() | 0) : 0;
    },
    mb_web_st_feeds() {
      const H = host();
      return H && H.streamFeeds ? (H.streamFeeds() | 0) : 0;
    },
    mb_web_st_codec(id, cmdPtr, cmdLen, dataPtr, dataLen) {
      const H = host();
      if (H && H.streamCodec) {
        H.streamCodec(id | 0, rt.readUtf8(cmdPtr, cmdLen), u8Slice(dataPtr, dataLen));
      }
    },
    mb_web_st_audio_here() {
      return typeof AudioContext !== "undefined" || typeof webkitAudioContext !== "undefined" ? 1 : 0;
    },
    mb_web_st_audio(id, dataPtr, dataLen) {
      const AC = typeof AudioContext !== "undefined" ? AudioContext : (typeof webkitAudioContext !== "undefined" ? webkitAudioContext : null);
      if (!AC) return;
      const bytes = u8Slice(dataPtr, dataLen);
      if (bytes.length < 4) return;
      const s = getAudioStream(id | 0);
      if (!s.ctx) {
        s.ctx = new AC({ sampleRate: 48000 });
        s.gain = s.ctx.createGain();
        s.gain.gain.value = s.volume;
        s.gain.connect(s.ctx.destination);
      }
      if (s.ctx.state === "suspended") s.ctx.resume().catch(() => {});
      // Interpret payload as interleaved 16-bit signed LE stereo PCM @ 48kHz
      const frames = Math.floor(bytes.length / 4);
      if (frames <= 0) return;
      const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
      const ab = s.ctx.createBuffer(2, frames, 48000);
      const ch0 = ab.getChannelData(0);
      const ch1 = ab.getChannelData(1);
      for (let i = 0; i < frames; i++) {
        ch0[i] = dv.getInt16(i * 4, true) / 32768;
        ch1[i] = dv.getInt16(i * 4 + 2, true) / 32768;
      }
      const src = s.ctx.createBufferSource();
      src.buffer = ab;
      src.connect(s.gain);
      const now = s.ctx.currentTime;
      const startAt = Math.max(now + 0.01, s.nextTime);
      src.start(startAt);
      const dur = frames / 48000;
      s.nextTime = startAt + dur;
      s.playedSec = now;
      s.queuedSec = Math.max(0, s.nextTime - now);
    },
    mb_web_st_audio_played(id) {
      const s = audioStreams.get(id | 0);
      return s && s.ctx ? s.ctx.currentTime * 1000 : 0;
    },
    mb_web_st_audio_queued(id) {
      const s = audioStreams.get(id | 0);
      return s && s.ctx ? Math.max(0, s.nextTime - s.ctx.currentTime) * 1000 : 0;
    },
    mb_web_st_audio_wanted(_id) {
      return 40.0;
    },
    mb_web_st_audio_volume(id, vol) {
      const s = getAudioStream(id | 0);
      s.volume = Math.max(0, Math.min(2, vol));
      if (s.gain) s.gain.gain.value = s.volume;
    },
    mb_web_st_flush(id, drain) {
      const H = host();
      if (H && H.streamFlush) H.streamFlush(id | 0, drain | 0);
      const s = audioStreams.get(id | 0);
      if (s && s.ctx) {
        s.nextTime = s.ctx.currentTime;
        s.queuedSec = 0;
      }
    },
    mb_web_st_layers() {
      const H = host();
      return H && H.streamLayers ? (H.streamLayers() | 0) : 0;
    },
    mb_web_st_pointer(id, pngPtr, pngLen, w, h, hx, hy) {
      const H = host();
      if (H && H.streamPointer) H.streamPointer(id | 0, u8Slice(pngPtr, pngLen), w, h, hx, hy);
    },
    mb_web_st_pointer_at(id, x, y, shown) {
      const H = host();
      if (H && H.streamPointerAt) H.streamPointerAt(id | 0, x, y, shown | 0);
    },
    mb_web_st_direct(id, route, after, what) {
      const H = host();
      if (H && H.streamDirect) H.streamDirect(id | 0, route, after, what | 0);
    },

    // Terminal bridge (ghostty-vt.wasm via host.js)
    mb_web_tm_open(cols, rows) {
      const H = host();
      return H && H.termOpen ? (H.termOpen(cols | 0, rows | 0) | 0) : 0;
    },
    mb_web_tm_write(id, dataPtr, dataLen) {
      const H = host();
      if (H && H.termWrite) H.termWrite(id | 0, u8Slice(dataPtr, dataLen));
    },
    mb_web_tm_resize(id, cols, rows, cw, ch) {
      const H = host();
      if (H && H.termResize) H.termResize(id | 0, cols | 0, rows | 0, cw | 0, ch | 0);
    },
    mb_web_tm_frame(id, flags) {
      const H = host();
      return allocRawBytes(H && H.termFrame ? H.termFrame(id | 0, flags | 0) : new Uint8Array(0));
    },
    mb_web_tm_modes(id) {
      const H = host();
      return H && H.termModes ? (H.termModes(id | 0) | 0) : 0;
    },
    mb_web_tm_scroll(id, kind, value) {
      const H = host();
      if (H && H.termScroll) H.termScroll(id | 0, kind | 0, value | 0);
    },
    mb_web_tm_select(id, kind, x0, y0, x1, y1) {
      const H = host();
      return H && H.termSelect ? (H.termSelect(id | 0, kind | 0, x0 | 0, y0 | 0, x1 | 0, y1 | 0) | 0) : 0;
    },
    mb_web_tm_text(id, sel) {
      const H = host();
      return rt.mkCStr((H && H.termText ? H.termText(id | 0, sel | 0) : "") || "");
    },
    mb_web_tm_mouse(id, action, button, mods, x, y, w, h, cw, ch) {
      const H = host();
      return allocRawBytes(
        H && H.termMouse
          ? H.termMouse(id | 0, action | 0, button | 0, mods | 0, x | 0, y | 0, w | 0, h | 0, cw | 0, ch | 0)
          : new Uint8Array(0),
      );
    },
    mb_web_tm_close(id) {
      const H = host();
      if (H && H.termClose) H.termClose(id | 0);
    },

    // Native bridge calls
    mb_web_ncall_call(namePtr, nameLen, paramsPtr, paramsLen) {
      const H = host();
      return H && H.nativeCall ? (H.nativeCall(rt.readUtf8(namePtr, nameLen), rt.readUtf8(paramsPtr, paramsLen)) | 0) : 0;
    },
    mb_web_ncall_state(id) {
      const H = host();
      return H && H.nativeState ? (H.nativeState(id | 0) | 0) : -1;
    },
    mb_web_ncall_result(id) {
      const H = host();
      return rt.mkCStr((H && H.nativeResult ? H.nativeResult(id | 0) : "") || "");
    },
    mb_web_ncall_end(id) {
      const H = host();
      if (H && H.nativeEnd) H.nativeEnd(id | 0);
    },

    // Pointer lock & gamepads (W3C Standard Gamepad layout: 9 doubles per pad)
    mb_web_pointer_lock(on) {
      if (typeof document === "undefined") return;
      try {
        if (on) {
          const target = document.querySelector("canvas") || document.documentElement;
          if (target && target.requestPointerLock) target.requestPointerLock();
        } else if (document.pointerLockElement && document.exitPointerLock) {
          document.exitPointerLock();
        }
      } catch {}
    },
    mb_web_pointer_locked() {
      return typeof document !== "undefined" && !!document.pointerLockElement ? 1 : 0;
    },
    mb_web_pointer_delta(outPtr) {
      const out = f64View(outPtr, 2);
      if (out.length >= 2) {
        out[0] = pointerDx;
        out[1] = pointerDy;
      }
      pointerDx = 0;
      pointerDy = 0;
    },
    mb_web_gamepads(outPtr, maxFields) {
      if (typeof navigator === "undefined" || typeof navigator.getGamepads !== "function") return 0;
      const pads = navigator.getGamepads() || [];
      const out = f64View(outPtr, maxFields | 0);
      const maxPads = Math.min(4, Math.floor(out.length / 9));
      let count = 0;
      for (let i = 0; i < pads.length && count < maxPads; i++) {
        const gp = pads[i];
        if (!gp || !gp.connected) continue;
        let bits = 0;
        const btns = gp.buttons || [];
        for (let b = 0; b < Math.min(17, btns.length); b++) {
          if (btns[b] && btns[b].pressed) bits |= 1 << b;
        }
        const axes = gp.axes || [];
        const o = count * 9;
        out[o] = gp.index | 0;
        out[o + 1] = 1;
        out[o + 2] = bits;
        out[o + 3] = axes[0] || 0;
        out[o + 4] = axes[1] || 0;
        out[o + 5] = axes[2] || 0;
        out[o + 6] = axes[3] || 0;
        out[o + 7] = btns[6] ? (btns[6].value || 0) : 0;
        out[o + 8] = btns[7] ? (btns[7].value || 0) : 0;
        count++;
      }
      return count | 0;
    },

    mb_web_log(sPtr, sLen) {
      const H = host();
      const s = rt.readUtf8(sPtr, sLen);
      if (H && H.log) H.log(s);
      else console.log(s);
    },
    mb_web_bench_mode() {
      const H = host();
      return H && H.benchMode ? (H.benchMode() | 0) : 0;
    },
    mb_web_exit(code) {
      const H = host();
      if (H && H.exit) H.exit(code | 0);
    },
    mb_web_set_cursor(kind) {
      const H = host();
      state.lastCursor = kind | 0;
      if (H && H.setCursor) H.setCursor(kind | 0);
    },
    mb_web_system_tip(textPtr, textLen) {
      const H = host();
      const t = rt.readUtf8(textPtr, textLen);
      state.lastSystemTip = t;
      if (H && H.setSystemTip) H.setSystemTip(t);
    },
    mb_web_env(namePtr, nameLen) {
      const H = host();
      const name = rt.readUtf8(namePtr, nameLen);
      const val = H && H.env ? H.env(name) : (typeof location !== "undefined" ? (new URLSearchParams(location.search).get(name) || "") : "");
      return rt.mkCStr(val);
    },
    mb_web_system_dark() {
      return mediaMatches("(prefers-color-scheme: dark)") ? 1 : 0;
    },
    mb_web_reduce_motion() {
      return mediaMatches("(prefers-reduced-motion: reduce)") ? 1 : 0;
    },
    mb_web_reduce_transparency() {
      const H = host();
      return H && H.reduceTransparency && H.reduceTransparency() ? 1 : 0;
    },
    mb_web_increase_contrast() {
      const H = host();
      if (H && H.increaseContrast) return H.increaseContrast() ? 1 : 0;
      return mediaMatches("(prefers-contrast: more)") ? 1 : 0;
    },
    mb_web_keys_platform() {
      if (typeof navigator === "undefined") {
        keysPlatformNav = null;
        keysPlatformVal = null;
        return -1;
      }
      if (navigator === keysPlatformNav && keysPlatformVal !== null) return keysPlatformVal;
      const uad = navigator.userAgentData;
      const p = (uad && uad.platform) || navigator.platform || "";
      const ua = navigator.userAgent || "";
      let out = -1;
      if (/iphone|ipad|ipod|ios/i.test(p) || /iphone|ipad|ipod/i.test(ua) || (/mac/i.test(p) && (navigator.maxTouchPoints | 0) > 1)) out = 1;
      else if (/mac/i.test(p)) out = 0;
      else if (/android/i.test(p) || /android/i.test(ua)) out = 2;
      else if (/win/i.test(p)) out = 3;
      else if (/linux|cros|x11/i.test(p)) out = 5;
      keysPlatformNav = navigator;
      keysPlatformVal = out;
      return out;
    },
    mb_web_native_pointing() {
      if (typeof matchMedia !== "function") return 0;
      return mediaMatches("(pointer: coarse)") ? 1 : mediaMatches("(pointer: fine)") ? 2 : 0;
    },
    // What pointing devices the machine has (@hostapi.pointer_kinds): the browser's `any-pointer` as a set, 1 none, 2
    // coarse, 4 fine; -1 where media queries cannot be asked.
    mb_web_pointer_kinds() {
      if (typeof matchMedia !== "function") return -1;
      const kinds = (mediaMatches("(any-pointer: coarse)") ? 2 : 0) | (mediaMatches("(any-pointer: fine)") ? 4 : 0);
      // (the primary's, a browser's `pointer`, in the bits above: 1 << 8 none, 2 << 8 coarse, 4 << 8 fine)
      const primary = mediaMatches("(pointer: fine)") ? 4 : mediaMatches("(pointer: coarse)") ? 2 : 1;
      return (kinds || 1) | (primary << 8);
    },
    // Whether they can hover (@hostapi.hover_kinds): the browser's `any-hover` as a set, 1 none, 2 hover.
    mb_web_hover_kinds() {
      if (typeof matchMedia !== "function") return -1;
      const any = (mediaMatches("(any-hover: none)") ? 1 : 0) | (mediaMatches("(any-hover: hover)") ? 2 : 0) || 1;
      // (the primary's, a browser's `hover`, in the bits above: 1 << 8 none, 2 << 8 hover)
      return any | ((mediaMatches("(hover: hover)") ? 2 : 1) << 8);
    },
    mb_web_frame_awaiting(n, whatPtr, whatLen) {
      const H = host();
      if (H && H.frameAwaiting) H.frameAwaiting(n | 0, rt.readUtf8(whatPtr, whatLen));
    },
    mb_web_set_outside() {
      const H = host();
      if (!H || !H.setOutside) return 0;
      H.setOutside((kind, id, st) => {
        const exp = wasm();
        if (exp && exp.web_outside) exp.web_outside(kind | 0, id | 0, st | 0);
      });
      return 1;
    },
    mb_web_set_back() {
      const H = host();
      if (!H || !H.setBack) return;
      H.setBack((kind, x, p, e) => {
        const exp = wasm();
        const wid = typeof H.windows === "function" ? (H.windows(4) | 0) : 0;
        if (exp && exp.web_back) exp.web_back(wid, kind | 0, x, p, e | 0);
      });
    },
    mb_web_back_enabled(on) {
      const H = host();
      if (H && H.backEnabled) H.backEnabled(!!on);
    },
    mb_web_back_enabled_for(wid, on) {
      if ((wid | 0) !== 0) return;
      const H = host();
      if (H && H.backEnabled) H.backEnabled(!!on);
    },
    mb_web_set_app_state() {
      const H = host();
      if (!H || !H.setAppState) return;
      H.setAppState((st) => {
        const exp = wasm();
        if (exp && exp.web_app_state) exp.web_app_state(st | 0);
      });
    },

    // Images, URLs & performance metrics
    mb_web_image_load(srcPtr, srcLen, maxPx) {
      const H = host();
      return H && H.imageLoad ? (H.imageLoad(rt.readUtf8(srcPtr, srcLen), maxPx | 0) | 0) : 0;
    },
    mb_web_image_load_bytes(dataPtr, dataLen, maxPx) {
      const H = host();
      return H && H.imageLoadBytes ? (H.imageLoadBytes(u8Slice(dataPtr, dataLen), maxPx | 0) | 0) : 0;
    },
    mb_web_image_info(id, outPtr) {
      const H = host();
      if (!H || !H.imageInfo) return 0;
      return H.imageInfo(id | 0, f64View(outPtr, 4)) | 0;
    },
    mb_web_image_free(id) {
      const H = host();
      if (H && H.imageFree) H.imageFree(id | 0);
    },
    mb_web_image_pixels(id, outPtr, outLen) {
      const H = host();
      const mem = rt.getMemory();
      const p = Number(outPtr);
      const n = outLen | 0;
      if (!H || !H.imagePixels || !mem || !p || n <= 0) return 0;
      const tmp = new Uint8Array(n);
      const ok = H.imagePixels(id | 0, tmp);
      if (ok !== 1) return 0;
      // `Array[Byte]` is a packed byte buffer (element stride 1).
      new Uint8Array(mem.buffer, p, n).set(tmp);
      return 1;
    },
    mb_web_pdf_open(dataPtr, dataLen) {
      const H = host();
      return H && H.pdfOpen ? (H.pdfOpen(u8Slice(dataPtr, dataLen)) | 0) : 0;
    },
    mb_web_pdf_pages(doc) {
      const H = host();
      return H && H.pdfPages ? (H.pdfPages(doc | 0) | 0) : -1;
    },
    mb_web_pdf_page_size(doc, page, outPtr) {
      const H = host();
      const out = f64View(outPtr, 2);
      out[0] = 0;
      out[1] = 0;
      if (H && H.pdfPageSize) H.pdfPageSize(doc | 0, page | 0, out);
    },
    mb_web_pdf_page_load(doc, page, maxPx) {
      const H = host();
      return H && H.pdfPageLoad ? (H.pdfPageLoad(doc | 0, page | 0, maxPx | 0) | 0) : 0;
    },
    mb_web_pdf_close(doc) {
      const H = host();
      if (H && H.pdfClose) H.pdfClose(doc | 0);
    },
    mb_web_open_url(urlPtr, urlLen) {
      const H = host();
      // (the URL as the app wrote it: a leading U+FEFF kept, so it is no mail or phone link here either)
      const url = wsTextDecoder.decode(u8Slice(urlPtr, urlLen));
      if (H && H.openUrl) return H.openUrl(url) ? 1 : 0;
      // (as host.js's H.openUrl: a mail or phone link handed to its app from this page, anything else a tab of its own)
      if (/^(?:mailto|tel):/i.test(url)) {
        window.location.assign(url);
        return 1;
      }
      window.open(url, "_blank", "noopener");
      return 1;
    },
    mb_web_gpu_ms() {
      const H = host();
      return H && H.gpuMs ? H.gpuMs() : -1;
    },
    mb_web_mem_bytes() {
      const mem = rt.getMemory();
      return mem ? mem.buffer.byteLength : 0;
    },
    // How many frames the app made were never drawn (none here: the page draws each frame as it is made).
    mb_web_frames_dropped() {
      return 0;
    },
    // A browser does not report per-process/thread CPU time (-1: not known here).
    mb_web_cpu_ms() {
      return -1;
    },
    // What the page's drawing has waited for its GPU process (hostapi's gpu_waits): five doubles into `out`.
    mb_web_gpu_waits(outPtr) {
      const H = host();
      if (!H || !H.gpuWaits || !outPtr) return 0;
      const said = H.gpuWaits();
      if (!said) return 0;
      f64View(outPtr, 5).set(said);
      return 1;
    },
    mb_web_perf_state() {
      return perfRecording ? 1 : 0;
    },
    mb_web_set_perf(on) {
      perfRecording = !!on;
      if (on) {
        perfLines.length = 0;
        perfBytes = 0;
      }
    },
    mb_web_perf_line(linePtr, lineLen) {
      if (!perfRecording) return;
      const line = rt.readUtf8(linePtr, lineLen) + "\n";
      perfLines.push(line);
      perfBytes += line.length;
      if (perfLines.length > 10000) {
        const dropped = perfLines.shift();
        perfBytes -= dropped.length;
      }
    },
    mb_web_perf_where() {
      return rt.mkCStr("memory://invar-perf.log");
    },
    mb_web_locale_compare(aP, aL, bP, bL, locP, locL) {
      const a = rt.readUtf8(aP, aL);
      const b = rt.readUtf8(bP, bL);
      const loc = rt.readUtf8(locP, locL);
      if (loc) {
        try {
          return Math.sign(a.localeCompare(b, loc));
        } catch {
          // An invalid language tag raises RangeError. Use the browser's locale.
        }
      }
      return Math.sign(a.localeCompare(b));
    },
    mb_web_preferred_languages() {
      // (@hostapi.preferred_languages: the browser's list, most preferred first, one a line)
      const nav = globalThis.navigator;
      let langs = nav && Array.isArray(nav.languages) && nav.languages.length ? nav.languages : [];
      if (!langs.length && nav && typeof nav.language === "string" && nav.language) langs = [nav.language];
      return rt.mkCStr(langs.filter((t) => typeof t === "string" && t && !t.includes("\n")).join("\n"));
    },
    mb_web_perf_size() {
      return perfBytes;
    },
    mb_web_perf_read() {
      const text = perfLines.join("");
      return allocRawBytes(new TextEncoder().encode(text));
    },
    mb_web_perf_open(go) {
      if (!perfLines.length) return 0;
      if (!go) return 1;
      const bytes = new TextEncoder().encode(perfLines.join(""));
      return triggerDownload("invar-perf.log", bytes, "text/plain") ? 1 : 0;
    },
    getenv() {
      return 0n;
    },
    fflush() {
      return 0;
    },
  };

  Object.assign(rt.imports.pion_rt, bridge);
  return {
    // A call into the instance from the page (its `main`): as every call the bridge makes, through the fail-stop.
    enter: (fn, ...args) => enter(fn, undefined, args),
    // The error that ended the instance, null while it runs.
    dead: () => (dead ? dead.error : null),
    frameTimes,
    keyUpEvents,
    state,
    getModsHeld: () => bridge.mb_web_mods_held(),
    getNonModKeysHeld: () => bridge.mb_web_non_mod_keys_held(),
    getNonModKeyDownSeq: () => bridge.mb_web_non_mod_key_down_seq(),
    bridge,
  };
}
