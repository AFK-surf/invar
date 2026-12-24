// Invar's web host (wasm32 + WebGL2, beside web/pion_host_bridge.mjs): a WebGL2 canvas drawing the
// same instances as the native renderers, canvas-2D text rasterized into an
// atlas, and a hidden textarea that receives the system input method.
(() => {
  const FAMILY = '-apple-system, BlinkMacSystemFont, "SF Pro Text", system-ui, "PingFang SC", "Noto Sans CJK SC", "Segoe UI", sans-serif';
  // the code face (style bit 2), its Han from the system's sans: those come after `monospace`, as they carry proportional
  // Latin of their own, which a system without one of the named code fonts would otherwise set its ASCII in
  // the serif face (style bit 4): a reader's 宋体
  const SERIF = '"Songti SC", "Noto Serif CJK SC", "Source Han Serif SC", SimSun, serif';
  const MONO = 'ui-monospace, "SF Mono", Menlo, Consolas, "JetBrains Mono", monospace, "PingFang SC", "Noto Sans CJK SC"';
  const ATLAS = 4096;
  const hostScriptSrc = (typeof document !== 'undefined' && document.currentScript && document.currentScript.src) ? String(document.currentScript.src) : '';
  const params = new URLSearchParams(location.search);
  const H = {};
  // (H.loadedTitle's: read as this host loads, before H.run gives the page its run's title)
  const loadedTitle = typeof document !== 'undefined' ? String(document.title || '').trim() : '';
  // The page's query parameter `n` for the program (host_web.pion's env): the address as it is now, else as it was when
  // this host loaded, so what the page's own start took off the address with history.replaceState before the program's
  // first frame read it (a drive's script, a sign-in's answer) is still given; "" when neither has it.
  let envSearch = null, envParams = null;
  const envCache = new Map();
  const envResolve = (key) => {
    const cur = envParams ? envParams.get(key) : null;
    return (cur ?? params.get(key)) ?? '';
  };
  H.env = (n) => {
    const search = typeof location !== 'undefined' ? location.search : '';
    if (search !== envSearch) {
      envSearch = search;
      envParams = search ? new URLSearchParams(search) : null;
      envCache.clear();
    }
    const key = String(n);
    if (envCache.has(key)) return envCache.get(key);
    const out = envResolve(key);
    envCache.set(key, out);
    return out;
  };
  let cb = null;
  let modifiersSaid = 0;
  const MB_KIND_LIQUID_SINGLE = 13;
  const MB_KIND_LIQUID_REG = 20;
  const MB_KIND_LIQUID_CLEAR = 21;
  const MB_KINDS = 22;
  // Cache indices only, past the all-kinds program. Keep every index below 32 for startNeeded's bit mask.
  const PLAIN_GLYPH = MB_KINDS + 1, PLAIN_BOX = MB_KINDS + 2;
  const SHORT_KINDS = [0, 2, 7, 11, MB_KIND_LIQUID_REG];
  const SHORT_INDEX = [];
  SHORT_KINDS.forEach((kind, i) => { SHORT_INDEX[kind] = PLAIN_BOX + 1 + i; });
  const PROGRAM_COUNT = PLAIN_BOX + 1 + SHORT_KINDS.length;
  const POST_MODES = 8;
  const GLASS_SLOTS = 32;
  // bare adaptive text (kind 7, slot 23 below 0): one box for the whole text, its centre in 21-22 and half its width and
  // height packed in 23 as -(hw * 4096 + hh) (packages/ui glass.pion bare_text_ink; glass_damage.h mb_bare_text_box)
  const bareTextBox = (f32, o) => {
    const v = -f32[o + 23];
    const w = Math.floor(v / 4096);
    return [f32[o + 21], f32[o + 22], Math.max(w, 1), Math.max(v - w * 4096, 1)];
  };
  function makeGlassSlots() {
    return Array.from({ length: GLASS_SLOTS }, () => ({
      bt: null, bfb: null, bw: 0, bh: 0, bf: 0, gamutP3: 0,
      under: null, underN: 0, picked: 0, grab: null, key: null, valid: false, used: 0, lastFrame: 0,
    }));
  }
  let canvas, gl, vs, vsAd, prog, progs = new Array(PROGRAM_COUNT).fill(null), progFlat, ufVp, progRect, urVp, urScale, urTop, urBlur, progGen = 0, progNow = null, postProgs = new Array(POST_MODES + 1).fill(null), vao, quadBuf, instTex, instTexRows = 0, blCompTex, glBound = null, atlasTex, standTex, ta, pw;
  // the glyphs' atlas's pages, every window's texture of it as many (H.atlasPages), and how far each is filled
  let atlasPagesN = 1, atlasUsed = [[0, 0]], atlasLayersMost = 256;
  let extParallel = null, pvs = null, progsAll = false;
  let pendingFlat = null, pendingRect = null, pendingPostProgs = new Array(POST_MODES + 1).fill(null), pendingAd = null, pendingAdPeak = null;
  // (the programs linking in the background, pendingProgs/pendingPostProgs, adopted as a frame first asks for one;
  // glGen: the context's generation, moved on as it is lost or made again, so a prewarm or async frame wait scheduled
  // for one never runs in the next)
  let glGen = 0, prewarmQueued = false, prewarmTimer = 0, prewarmIsIdle = false, prewarmInFlight = null, prewarmPlan = null, prewarmPolls = 0, prewarmNeedIdle = false, prewarmTarget = null;
  let shaderWaitRaf = 0, shaderWaitStart = 0, shaderWaitReadyCount = 0, shaderWaitHidden = false, shaderDeferred = false, presentedOnce = false, lastPresentAt = 0, onFirstPresented = null;
  let mainPresentedOnce = false;
  const onFirstPresentedListeners = new Set();
  let activeBackendKind = 'pending', backendFallbackReason = null;
  let deviceGen = 0, fallbackLocked = false;
  let canvasContextAcquired = false, canvasConfigured = false, firstFrameSubmitted = false;
  let wgpuState = null, wgpuWin = null, wgpuPipelinesPending = 0, wgpuFramePipelinesPending = 0, wgpuPreprobe = null;
  let wgpuLayerGen = 0;
  let cpuImagePixelsBytes = 0;
  const CPU_IMAGE_PIXELS_BUDGET = 64 * 1024 * 1024;
  let canvasAbort = null, rebindCanvasEl = null, activePointers = new Map();
  let frameDeferredThisTick = false;
  let resolveReady = null, readySettled = false;
  H.ready = new Promise((resolve) => { resolveReady = resolve; });
  function isMobileBrowser() {
    try {
      const nav = (typeof window !== 'undefined' && window.navigator)
        || (typeof navigator !== 'undefined' ? navigator : null);
      if (!nav) return false;
      if (nav.userAgentData && nav.userAgentData.mobile === true) return true;
      const uaPlatform = String((nav.userAgentData && nav.userAgentData.platform) || '');
      const navPlatform = String(nav.platform || '');
      const ua = String(nav.userAgent || '');
      const mobileRe = /iphone|ipad|ipod|ios|ipados|android|mobile/i;
      const tabletRe = /\btablet\b(?!\s*pc)/i;
      if (mobileRe.test(uaPlatform) || mobileRe.test(navPlatform) || mobileRe.test(ua)
        || tabletRe.test(uaPlatform) || tabletRe.test(navPlatform) || tabletRe.test(ua)) {
        return true;
      }
      const maxTouch = Number(nav.maxTouchPoints) || 0;
      if ((/mac/i.test(uaPlatform) || /mac/i.test(navPlatform) || /macintosh/i.test(ua)) && maxTouch > 1) {
        return true;
      }
      if (!/win|mac/i.test(uaPlatform + ' ' + navPlatform + ' ' + ua)
        && maxTouch > 0
        && typeof window !== 'undefined'
        && typeof window.orientation === 'number') {
        return true;
      }
      if (/^linux\s+(?:armv|aarch64)/i.test(navPlatform) && /x86_64/i.test(ua) && maxTouch > 1) {
        return true;
      }
      return false;
    } catch {
      return false;
    }
  }
  function isSafariDesktopBrowser() {
    try {
      const nav = (typeof window !== 'undefined' && window.navigator)
        || (typeof navigator !== 'undefined' ? navigator : null);
      if (!nav) return false;
      const ua = String(nav.userAgent || '');
      if (!ua) return false;
      return /applewebkit/i.test(ua)
        && !/chrome|chromium|crios|edg|opr|opera|firefox|fxios|electron/i.test(ua);
    } catch {
      return false;
    }
  }
  function isWebKitBrowser() {
    try {
      const nav = (typeof window !== 'undefined' && window.navigator)
        || (typeof navigator !== 'undefined' ? navigator : null);
      if (!nav) return false;
      const ua = String(nav.userAgent || '');
      if (!ua) return false;
      if (/ipad|iphone|ipod/i.test(ua)) return true;
      if (/macintosh/i.test(ua) && Number(nav.maxTouchPoints || 0) > 1) return true;
      return /applewebkit/i.test(ua)
        && !/chrome|chromium|edg|opr|opera|firefox|electron/i.test(ua);
    } catch {
      return false;
    }
  }
  function rawRequestedBackend() {
    return String(H.env('INVAR_WEB_BACKEND') || '').trim().toLowerCase();
  }
  function autoFallbackReason() {
    const raw = rawRequestedBackend();
    if (raw && raw !== 'auto') return null;
    if (isMobileBrowser()) return 'wgpu-mobile-fallback';
    if (isSafariDesktopBrowser()) return 'wgpu-safari-fallback';
    return null;
  }
  function requestedBackend() {
    const raw = rawRequestedBackend();
    if (!raw || raw === 'auto') return 'webgpu';
    return raw;
  }
  function wantsWebGPU() {
    return requestedBackend() === 'webgpu' && !autoFallbackReason() && !fallbackLocked;
  }
  function isWgpuActive() {
    return activeBackendKind === 'webgpu' && !!(wgpuState && !wgpuState.lost && wgpuState.device);
  }
  function markBackendReady(kind, fallbackReason = null) {
    activeBackendKind = kind;
    backendFallbackReason = fallbackReason;
    if (!readySettled) {
      readySettled = true;
      if (resolveReady) {
        const fn = resolveReady;
        resolveReady = null;
        fn({ backend: activeBackendKind, fallbackReason: backendFallbackReason });
      }
    }
  }
  function dispatchHostEvent(name, detail) {
    try {
      if (typeof window !== 'undefined' && typeof window.dispatchEvent === 'function') {
        const cancelable = name === 'invar:fatal';
        const ev = typeof CustomEvent === 'function'
          ? new CustomEvent(name, { detail, cancelable })
          : { type: name, detail, cancelable };
        window.dispatchEvent(ev);
      }
    } catch {}
  }
  let startNeededGen = -1, startNeededScale = 0, startNeededPending = [];
  let pendingFences = [];
  // Page context only. Undefined until the first interactive frame, null on other renderers (until a slow link wait
  // promotes it).
  // shaderWaitHidden: the page was hidden, sent away or frozen during the current wait, so its length proves nothing.
  let coldDraws, pageAway = false, pageFrozen = false;
  let pendingProgs = new Array(PROGRAM_COUNT).fill(null);
  let curW = 0, curH = 0, curScale = 1;
  const rtW = () => curW || canvas.width;
  const rtH = () => curH || canvas.height;
  const rtScale = () => curScale || dpr;
  let U = {};
  let cssW = 0, cssH = 0, dpr = 1;
  let rectLeft = 0, rectTop = 0, rectValid = false;
  // the document and window of the window drawn or handled now (winUse: the page's own, but while a window opened beside
  // it is in place)
  let doc = typeof document !== 'undefined' ? document : null, hostWin = window;
  // The windows of the run (H.windows, ---- windows ---- below): 0 the page, 1..15 windows opened beside it; winActive
  // the one whose frame or input is handled now; winsOpen how many beside the page are open.
  const MB_WINS = 16;
  const wins = new Array(MB_WINS).fill(null);
  let winActive = 0, winsOpen = 0;
  let sizeDirty = true, sizeObserver = null;
  // the numbers of an instance (packages/ui/src/scene.pion)
  const INST = 64;
  // What the GPU reads of an instance: its 64 numbers 16 RGBA32F texels of instTex, 64 instances to a row of
  // INST_TEX_W (frameUpload), fetched by the vertex shader (u_inst, unit 6): WebGL2 promises 16 vertex attributes, so
  // the main programs take one, the quad's corner and vertex (quadBuf).
  const INST_TEX_W = 1024;
  let f32 = new Float32Array(INST * 4096);
  let pending = false, pendingRaf = 0;
  window.__logs = [];
  // (what H.log keeps: all of it where a test drives the page, which reads it whole and by its lines' places; else the
  // last LOGS_MOST lines, a page left open logging on for days not growing without end)
  const LOGS_MOST = typeof navigator !== 'undefined' && navigator.webdriver ? Infinity : 2000;

  // ---- frames ----
  // A picture at a declared moment (?shot_at=MS, scripts/web-shot.mjs): the run's frames are on a clock of their own,
  // 1/60 s a frame from 0, as a stable run's on macOS (mac_app.m), and drawn one a display frame whether the app asks
  // for them or not, until that clock reaches MS; that frame drawn, no other, and the page says so (window.__shot:
  // its frame and time, "SHOT n t" on the log). The clock stands still while the app awaits the host (an image
  // decoding: what its last frame said), so the picture is of the app at MS on its own clock, however fast the
  // machine is. The app's timers and its reads of the clock are on that clock too.
  // Never "once the app is at rest": that is settling by another name (a moment is declared, or a drive waits for the
  // page's own named event); shot_at that is no moment in ms fails at once (window.__shot.fail, "SHOT FAIL").
  const shotParam = params.get('shot_at');
  const shotAt = shotParam === null ? -1 : /^[0-9]+(\.[0-9]+)?$/.test(shotParam) ? Number(shotParam) : -2;
  let clock = 0;
  let frames = 0, inFrame = false, lastRafTs = -1;
  // The display's frame as the quickest of the run's frames tell it: a missed turn or a late wake, which displayFrame
  // follows, hardly moves it (glyphAheadAfterFrame's allowance: no longer for the page running late).
  let framePeriod = 1000 / 60;
  // Chrome on Android gives a page's main thread 60 frames a second at most, whatever the display's (its
  // kThrottleMainFrameTo60Hz), but while a finger moves. A page the browser scrolls does not feel it; this one draws its
  // own scrolling, so all that moves by itself, a flick gliding on first, went at half a 120 Hz display's frames.
  // A worker's frames are not held back, nor is a canvas whose control was handed over, which gives the display its
  // pictures itself rather than with the page's next frame: so there the frames are asked of a worker (pageFrame) and
  // the canvas drawn is the one handed over (surfaceOf).
  // A finger's moves are told the page once a frame of its own, so there they are taken as they happen instead and
  // placed at each frame's own time (fingersDue).
  // Every browser built on Chromium there is taken so (Edge, Opera, Samsung Internet); a WebView is not held back.
  // INVAR_FRAME_WORKER: 0 for never, 1 for wherever it can be had.
  const FRAME_WORKER = (() => {
    const said = H.env('INVAR_FRAME_WORKER');
    if (said === '0' || shotAt !== -1 || typeof Worker !== 'function' || typeof Blob !== 'function' ||
        typeof HTMLCanvasElement !== 'function' || !HTMLCanvasElement.prototype.transferControlToOffscreen) return false;
    if (said === '1') return true;
    const ua = String((typeof navigator !== 'undefined' && navigator.userAgent) || '');
    return /android/i.test(ua) && /chrome\/\d/i.test(ua) && !/; wv\)/.test(ua);
  })();
  // (its frames run on a little after the last one asked for: one asked for late in a frame is had at the next, not a
  // turn after; and one asked for just after a turn nobody had asked for takes that turn, late, as a display's frame
  // waits for a page still at the last: a page a little over one frame's time then draws nearly each, not every other.
  // An ask says the display frame last drawn, which may be the page's own frame's, met first: neither that turn nor one
  // before it is answered with, late or as it comes, so no display frame is drawn twice)
  function frameWorkerMain() {
    const LATE_MS = 16;
    let want = 0, drawn = 0, on = false, left = 0, spare = -1;
    const answer = (ask, ts) => {
      want = 0;
      spare = -1;
      left = 12;
      postMessage([ask, performance.timeOrigin + ts]);
    };
    // (the two threads may be told one display frame's time a hair apart)
    const past = (ts) => performance.timeOrigin + ts > drawn + 1;
    const turn = (ts) => {
      if (want) {
        if (past(ts)) answer(want, ts);
      } else {
        spare = ts;
        if (--left <= 0) {
          on = false;
          return;
        }
      }
      requestAnimationFrame(turn);
    };
    onmessage = ({ data }) => {
      drawn = data[1];
      if (spare >= 0 && performance.now() - spare < LATE_MS && past(spare)) {
        answer(data[0], spare);
        if (on) return;
        on = true;
        requestAnimationFrame(turn);
        return;
      }
      want = data[0];
      if (on) return;
      on = true;
      left = 12;
      requestAnimationFrame(turn);
    };
  }
  let frameWorker = null;       // (false: none to be had, or given up)
  let frameWorkerTold = false;  // it has answered since the page was last shown: until then the page's frames are asked too
  let frameAsks = [], frameAskNext = 1, frameAskRaf = 0;
  let frameAsked = 0, frameAskCount = 0;  // the ask out, by its number (0: none)
  let frameDrawnAt = -1;  // the display frame last drawn, the worker's or the page's own
  // A worker gone quiet stops nothing: an ask still out after FRAME_ASK_MS is asked of the page too, as every one is
  // from then until the worker answers again. (One timer looks now and then: none is set for each frame.)
  const FRAME_ASK_MS = 150;
  let frameAskTimer = 0, frameAskedAt = 0;
  function frameAskWatched(ms = FRAME_ASK_MS) {
    if (frameAskTimer) return;
    frameAskTimer = setTimeout(() => {
      frameAskTimer = 0;
      if (!frameAsked || !frameWorker) return;
      const left = frameAskedAt + FRAME_ASK_MS - performance.now();
      if (left > 0) return frameAskWatched(left);
      frameWorkerTold = false;
      frameAsksByPage();
    }, ms);
  }
  function frameAsksDue(ts) {
    if (frameAskRaf) { cancelAnimationFrame(frameAskRaf); frameAskRaf = 0; }
    frameAsked = 0;
    // (never past now: the worker waits for one after it)
    frameDrawnAt = Math.min(ts, performance.now());
    fingersDue(ts);
    // (what the moves asked for just now too: drawn with them)
    const due = frameAsks;
    frameAsks = [];
    for (const a of due) if (a.f && !stopped) a.f(ts);
  }
  function frameAsksByPage() {
    if (!frameAskRaf) frameAskRaf = requestAnimationFrame((ts) => { frameAskRaf = 0; frameAsksDue(ts); });
  }
  function frameAsk() {
    if (frameAsked || !frameWorker) return;
    frameAsked = ++frameAskCount;
    frameAskedAt = performance.now();
    try {
      frameWorker.postMessage([frameAsked, performance.timeOrigin + frameDrawnAt]);
    } catch {
      frameWorkerFailed();
      return;
    }
    if (!frameWorkerTold) frameAsksByPage();
    else frameAskWatched();
  }
  function frameWorkerEnd() {
    fingers.clear();
    frameAsked = 0;  // (none is out: the page shown or hidden after asks nothing anew)
    if (frameAskTimer) { clearTimeout(frameAskTimer); frameAskTimer = 0; }
    if (frameWorker) frameWorker.terminate();
    frameWorker = false;
  }
  function frameWorkerFailed() {
    fingersTold(true);
    frameWorkerEnd();
    if (frameAsks.length && !stopped) frameAsksByPage();
  }
  function frameWorkerReady() {
    if (frameWorker !== null) return !!frameWorker;
    frameWorker = false;
    try {
      const url = URL.createObjectURL(new Blob([`(${frameWorkerMain})()`], { type: 'text/javascript' }));
      try { frameWorker = new Worker(url); } finally { URL.revokeObjectURL(url); }
      frameWorker.onerror = (e) => {
        if (e.preventDefault) e.preventDefault();
        frameWorkerFailed();
      };
      frameWorker.onmessage = ({ data }) => {
        // (its answer to an ask the page's own frame has met, or from before the page was shown again, says nothing of
        // the one out now, nor that it answers still)
        if (data[0] !== frameAsked) return;
        frameWorkerTold = true;
        frameAsksDue(data[1] - performance.timeOrigin);
      };
      document.addEventListener('visibilitychange', () => {
        frameWorkerTold = false;
        // (a finger lifted while it is hidden may never be told of; one still down is taken up again as it moves)
        if (document.visibilityState === 'hidden') { fingersTold(true); fingers.clear(); }
        if (frameAsked) { frameAsked = 0; frameAsk(); }
      });
    } catch {
      frameWorker = false;
    }
    return !!frameWorker;
  }
  // requestAnimationFrame for the page's window, at the display's own rate; cancelPageFrame takes it back.
  function pageFrame(f) {
    if (!FRAME_WORKER || !frameWorkerReady()) return requestAnimationFrame(f);
    const id = -frameAskNext++;
    frameAsks.push({ id, f });
    frameAsk();
    return id;
  }
  function cancelPageFrame(id) {
    if (id > 0) cancelAnimationFrame(id);
    else for (const a of frameAsks) if (a.id === id) a.f = null;
  }
  // The fingers whose moves are taken as they happen (pointerrawupdate): by pointer id, `last` and `before` the newest
  // two samples passed, `next` those since, `at` the place the app was last told and `said` its time. Samples come at
  // the screen's own rate, not a frame's: told as they are, some frames move by one and some by two. So each frame is
  // told the place at one same moment before it, between the samples either side of it, or a little past the newest, as
  // Android's own views and the browser's pointermove have it (their 5 ms before the frame, at most 8 past a sample). A
  // frame with no sample since is no sign that the finger stopped: a screen read 60 or 90 times a second has none for
  // every other frame of a 120 Hz display's, or one comes late. It goes on as far as that and waits there; only a
  // finger unheard of for two samples' time and more is at rest, and brought back to where it was last. Across or down,
  // each by itself, it only waits while still near where it came down: a press is not to turn into a drag, nor a drag
  // across into one down, by where the finger may have gone.
  const fingers = new Map();
  const FINGER_BEFORE_MS = 5, FINGER_PAST_MS = 8, FINGER_REST_MS = 24, FINGER_SLOP = 12;
  let fingersSaidAt = -1;  // the latest time told of any finger: nothing told after is told as before it (ptr)
  function fingerSample(e) {
    const f = fingers.get(e.pointerId);
    if (!f) return;
    const list = typeof e.getCoalescedEvents === 'function' ? e.getCoalescedEvents() : null;
    const view = evWin(e);
    for (const c of list && list.length > 0 ? list : [e]) {
      // (each after the one before, whatever it says)
      const t = Math.max(c.timeStamp > 0 ? c.timeStamp : e.timeStamp, f.newest + 0.01);
      f.newest = t;
      f.next.push({ clientX: c.clientX, clientY: c.clientY, timeStamp: t, view });
    }
    frameAsk();
  }
  function fingersDue(ts) {
    const at = ts - FINGER_BEFORE_MS, tell = [];
    let more = false;
    for (const [id, f] of fingers) {
      const had = tell.length;
      let came = false;
      while (f.next.length > 0 && f.next[0].timeStamp <= at) {
        f.before = f.last;
        f.last = f.next.shift();
        came = true;
        if (f.last.timeStamp > f.said) tell.push({ id, f, e: f.last });
      }
      const a = f.next.length > 0 ? f.last : f.before, b = f.next.length > 0 ? f.next[0] : f.last;
      const span = a && b ? b.timeStamp - a.timeStamp : 0;
      const heard = f.next.length > 0 || came;
      const waits = !heard && f.past && at - f.last.timeStamp < Math.max(2 * span, FINGER_REST_MS);
      // (brought to rest, and a sample from before that come only now: where it was then, not on from there)
      const owed = came && !f.past && f.last.timeStamp <= f.said;
      let to = null, past = false;
      if (owed && f.next.length === 0) {
        to = { ...f.last, timeStamp: at };
      } else if (span >= 2 && span <= 20 && (heard || waits)) {
        const t = Math.min(at, b.timeStamp + Math.min(span / 2, FINGER_PAST_MS)), k = (t - a.timeStamp) / span;
        to = { clientX: a.clientX + (b.clientX - a.clientX) * k, clientY: a.clientY + (b.clientY - a.clientY) * k,
          timeStamp: t, view: b.view };
        past = f.next.length === 0 && t > b.timeStamp;
        if (waits) {
          for (const c of ['clientX', 'clientY']) if (Math.abs(b[c] - f.down[c]) < FINGER_SLOP) to[c] = f.at[c];
          if (to.clientX === f.at.clientX && to.clientY === f.at.clientY) to = null;
        }
      } else if (tell.length > had) {
        // (told of its newest sample just now, and its samples too near each other, or too far, to go on by)
      } else if (f.past && (f.next.length > 0 || at - f.last.timeStamp < FINGER_REST_MS)) {
        // (as much, but placed past that sample: it waits where it is, not at rest yet)
        past = true;
      } else if (f.past || owed) {
        // (at rest: where its newest sample was)
        to = { ...f.last, timeStamp: at };
      }
      if (to && to.timeStamp > (tell.length > had ? f.last.timeStamp : f.said)) tell.push({ id, f, e: to });
      f.past = past;
      more = more || f.next.length > 0 || f.past;
    }
    fingersTell(tell);
    if (more) frameAsk();
  }
  // Tells the app of `tell`, the moves of one finger or more, in the order they were made. (The app may end itself, or
  // the fingers be called off, by any of them.)
  function fingersTell(tell) {
    const last = new Map();
    for (const m of tell) last.set(m.id, m);
    tell.sort((a, b) => a.e.timeStamp - b.e.timeStamp);
    for (const m of tell) {
      if (fingers.get(m.id) !== m.f) continue;
      m.f.said = m.e.timeStamp;
      m.f.at = m.e;
      // 14 records a move with more samples to come. Only the last (11) settles layout.
      ptr(last.get(m.id) === m ? 11 : 14, m.e, m.id);
    }
  }
  // What is still to be told of them, before what comes after it (a finger down, up or called off), and with `rest`
  // those placed past their newest sample brought back to it. They are the page's window's: nothing in one beside it
  // tells them.
  function fingersTold(rest = false) {
    if (winActive !== 0) return;
    const tell = [];
    for (const [id, f] of fingers) {
      const had = tell.length;
      for (const e of f.next) if (e.timeStamp > f.said) tell.push({ id, f, e });
      let owed = false;
      if (f.next.length > 0) {
        f.before = null;
        f.last = f.next[f.next.length - 1];
        f.next = [];
        // (at rest, and all of them from before that: where it was then, as in fingersDue)
        owed = !f.past && tell.length === had;
      }
      // (one placed past its newest sample, and none since: its next frame still brings it back)
      if (tell.length > had) f.past = false;
      else if (owed || (rest && f.past)) tell.push({ id, f, e: { ...f.last, timeStamp: f.said } });
    }
    fingersTell(tell);
  }
  // What the canvas `el` is drawn through: itself, or its control handed over (above). The page goes on reading and
  // setting the size on the element, whose own no longer says or sets anything.
  const surfaces = new WeakMap();
  function surfaceOf(el) {
    let s = surfaces.get(el);
    if (s) return s;
    s = el;
    // (handed over for good: only where its size can be made to say the other's)
    const sides = ['width', 'height'];
    if (FRAME_WORKER && winActive === 0 && Object.isExtensible(el) &&
        sides.every((side) => (Object.getOwnPropertyDescriptor(el, side) || { configurable: true }).configurable)) {
      try { s = el.transferControlToOffscreen(); } catch { s = el; }
      const to = s;
      if (to !== el) for (const side of sides) {
        Object.defineProperty(el, side, { configurable: true, get: () => to[side], set: (v) => { to[side] = v; } });
      }
    }
    surfaces.set(el, s);
    return s;
  }
  // A frame's time is the display's (the one its window's requestAnimationFrame says), as the phones' own apps have
  // theirs (MBView's vsync, ios_app.m's target), not when it happens to be built: that comes a little after, sooner in
  // one frame than in the next, and what glides by the clock then moved by unequal steps at even frames. Never before
  // what the app was already told of or read off the clock since the last frame (a finger let go), always after that
  // frame, and the clock's own where the browser says none, or the page is far behind it.
  const FRAME_BEHIND_MS = 50;
  let toldAt = -1;  // the latest an event was told at, or H.now read outside a frame
  // (`last`: the window's own last frame's, each window drawn at its own display's)
  function frameTime(ts, last) {
    const now = performance.now();
    const t = Math.max(displayTime(ts, now), Math.min(toldAt, now));
    return last.at = t > last.at ? t : now;
  }
  // (the display's frame `ts`, on this page's clock, as seen at `now`: the clock's own where there is none to go by)
  function displayTime(ts, now) {
    return ts <= now && now - ts < FRAME_BEHIND_MS ? ts : now;
  }
  function tick(rafTs) {
    const entered = performance.now();
    pending = false;
    pendingRaf = 0;
    if (typeof rafTs === 'number' && rafTs >= 0) {
      if (lastRafTs >= 0) {
        const dt = rafTs - lastRafTs;
        if (dt >= 3 && dt <= 25) {
          displayFrame = displayFrame * 0.8 + dt * 0.2;
          framePeriod += (dt - framePeriod) * (dt < framePeriod ? 0.5 : 0.02);
        }
      }
      lastRafTs = rafTs;
    } else {
      lastRafTs = -1;
    }
    resize();
    inFrame = true;
    frameDeferredThisTick = false;
    frameBegins();
    const t = shotAt >= 0 ? clock : frameTime(rafTs, frame0);
    // (what it waits for said again by the frame, if it still does: H.wakeAfter, from its time)
    wakes0.at = -1;
    buildingFor = t;
    // the soft keyboard over the canvas's foot: the app laid out above it, the canvas keeping its size (as the phones'
    // apps keep their drawables', ios_app.m's drawFor)
    cb.frame(cssW, Math.max(1, cssH - keyboardOver()), dpr, t);
    buildingFor = -1;
    inFrame = false;
    if (stopped) return;
    if (shotAt === -2) {
      frames++;
      const fail = 'shot_at is a moment in ms on the run\'s clock, not ' + JSON.stringify(shotParam);
      window.__shot = { frame: frames, t, fail };
      H.log('SHOT FAIL: ' + fail);
      return;
    }
    if (shotAt < 0) {
      frames++;
      if (!inGestureTick) glyphAheadAfterFrame(entered);
      resumeDeferredIdlePrewarm();
      return;
    }
    if (frameDeferredThisTick) return; // deferred (e.g. WebGPU init or pipeline compile): retry when ready
    frames++;
    if (awaiting > 0) return;  // the clock stands still; the host's answer asks for the next frame
    if (t >= shotAt) {
      window.__shot = { frame: frames, t };
      H.log(`SHOT ${frames} ${t}`);
      return;
    }
    clock = frames * (1000 / 60);
    H.requestFrame();
  }
  // (no frame before the host knows what it decodes: H.run)
  let known = false;
  // The app's instance ended by what it threw (pion_host_bridge.mjs's fail-stop): the frame asked for called off, none
  // asked for after it (a window beside the page's too: H.requestFrame asks for theirs), and no wait still due draws
  // one. (The bridge enters the instance for none of them either.)
  let stopped = false;
  let inGestureTick = false;
  let idlePrewarmCb = null;
  let idlePrewarmPhase = 0; // 0: cv2 prealloc, 1: JS scroll helpers, 2: Wasm steps, 3: done
  let idlePrewarmWasmStep = 0;
  let idlePrewarmHandle = 0;
  let idlePrewarmIsIdle = false;
  let idlePrewarmCancelled = false;
  let idlePrewarmDeferred = false;
  let idlePrewarmVisible = null;
  const IDLE_PREWARM_AHEAD_WAIT_MAX_MS = 5000;
  let idlePrewarmWaitAhead = false;
  let idlePrewarmWaitTimer = 0;
  let idleGlyphCacheOnly = false;
  H.stop = () => {
    stopped = true;
    stopIdlePrewarm();
    clearGlyphAhead();
    glyphWorkerEnd();
    blPyCache = null;
    for (const s of wins) if (s) s.blPyCache = null;
    groups.clear();
    expanded = new Float32Array(0);
    bootStageCb = null;
    if (typeof cancelWgpuPreprobe === 'function') cancelWgpuPreprobe();
    stopPrewarmAndPending();
    // Teardown contract: H.stop() must NEVER re-enter WASM/JS outside callbacks
    // (clearLayerReadReqs(false)), unlike live-instance recovery in fallbackToWebGL2 /
    // contextLost which notifies waiters with -1 via clearLayerReadReqs(true).
    if (typeof clearLayerReadReqs === 'function') clearLayerReadReqs(false);
    for (const v of views.values()) if (isVideo(v)) freeVideoPicture(v);
    // (a camera let go as the app ends: none held after it, an ask still out answered into nothing)
    for (const v of views.values()) if (v.kind === 6) { v.camGen++; camStop(v); }
    if (typeof destroyWgpuDevice === 'function') destroyWgpuDevice();
    if (!readySettled) markBackendReady('none', 'stopped');
    if (pendingRaf) cancelPageFrame(pendingRaf);
    frameWorkerEnd();
    pending = false;
    pendingRaf = 0;
    for (let i = 1; i < MB_WINS; i++) {
      const s = wins[i];
      if (s && s.raf) {
        try { s.win.cancelAnimationFrame(s.raf); } catch {}
        s.raf = 0;
        s.pending = false;
      }
    }
    if (typeof H.micStop === 'function') H.micStop();
    // (what the pickers and drops still hold: let go, none of it read or told after)
    picksAllEnd();
    if (typeof clearPendingClipImages === 'function') clearPendingClipImages();
    if (typeof clearMediaCaches === 'function') clearMediaCaches();
    if (shotAt >= 0 && window.__shot === undefined) {
      const fail = 'app stopped after fatal error';
      const t = buildingFor >= 0 ? buildingFor : clock;
      window.__shot = { frame: frames, t, fail };
      H.log('SHOT FAIL: ' + fail);
    }
  };
  H.stopped = () => stopped;
  // (and one of each window open beside the page, at that window's own display frame: tickSlot)
  H.requestFrame = () => {
    if (stopped || !cb || !known || window.__done !== undefined || window.__shot !== undefined) return;
    if (!pending) {
      pending = true;
      pendingRaf = pageFrame(tick);
    }
    if (winsOpen) slotFrames();
  };
  // The frame a touch asked for, drawn while the browser still handles that touch rather than at the display's next:
  // iOS brings its soft keyboard up for a field focused (setIme's focus) only while a person's gesture is handled, and
  // a requestAnimationFrame later is out of it, so a field tapped took the focus with no keyboard, which came up only on
  // a second tap (its pointerdown's focus, setupInput). The display's frame asked for is called off: drawn once.
  function frameInGesture() {
    if (!pending || !pendingRaf || shotAt >= 0 || winActive !== 0) return;
    cancelPageFrame(pendingRaf);
    const prevGesture = inGestureTick;
    inGestureTick = true;
    try {
      tick();
    } finally {
      inGestureTick = prevGesture;
    }
  }
  // A frame asked for what moves on by the clock that needs only `hz` a second (@hostapi.frames_paced: a slow fill, a
  // spinner): on high-refresh displays where 1000/hz exceeds 1.5 display frames, pace via H.wakeAfter instead of
  // waking every rAF.
  H.framesPaced = (hz) => {
    if (shotAt >= 0 || !(hz > 0) || 1000 / hz <= displayFrame * 1.5) H.requestFrame();
    else H.wakeAfter(Math.max(1, 1000 / hz - 0.5 * displayFrame));
  };
  // (a run to a declared moment draws every frame to it: its timers are on its clock, due at the frame they fall in)
  // The frame `ms` after the one being built (its time), else after now: drawn at the first of the display's frames at
  // or past it, the ones before drawing nothing (not the one after a timer happens to fire: a step a frame or two
  // late by as much as that falls, a resident cycle's steps unevenly apart), the timer two frames before it.
  // Each window waits for its own (the page's wakes0, one beside it its slot's wake: the window H.wakeAfter is said in),
  // drawn at its own display's frame.
  const wakes0 = { at: -1 };
  const frame0 = { at: -1 };  // (and the time of its last frame: frameTime)
  let buildingFor = -1;
  // the display's frame (ms), as two of its frames come apart while a wait is due (60 a second until one has)
  let displayFrame = 1000 / 60, lastDue = -1;
  H.wakeAfter = (ms) => {
    if (stopped || shotAt >= 0) return;
    const wid = winActive, slot = wid === 0 ? null : wins[wid];
    const wake = slot ? slot.wake : wakes0;
    const raf = slot ? (f) => { if (!slot.closed) slot.win.requestAnimationFrame(f); } : pageFrame;
    const at = (buildingFor >= 0 ? buildingFor : performance.now()) + ms;
    if (wake.at >= 0 && wake.at <= at) return;
    wake.at = at;
    const due = (ts) => {
      if (stopped) { wake.at = -1; lastDue = -1; return; }
      if (lastDue >= 0 && ts - lastDue > 0 && ts - lastDue < 100) displayFrame = ts - lastDue;
      lastDue = ts;
      if (wake.at !== at) return;
      // (by the time it would be drawn for, not when it is come to: late, it is still a frame before what is waited for)
      if (displayTime(slot ? evClock(ts, slot.win) : ts, performance.now()) < at - 0.5) {
        raf(due);
        return;
      }
      wake.at = -1;
      lastDue = -1;
      if (stopped || !cb || !known || window.__done !== undefined || window.__shot !== undefined) return;
      if (slot) {
        if (!slot.closed && !slot.pending) tickSlot(slot, ts);
      } else if (!pending) {
        pending = true;
        tick(ts);
      }
    };
    const lead = Math.max(0, at - performance.now() - 2 * displayFrame);
    setTimeout(() => { if (!stopped) raf(due); }, lead);
  };
  H.now = () => {
    if (shotAt >= 0) return clock;
    const t = performance.now();
    if (!inFrame) toldAt = t;
    return t;
  };
  H.ownClock = () => shotAt >= 0;
  // the time of day (@hostapi.wall_ms): a run to a declared moment's from a fixed day (@ui.tester_wall's), on with its
  // clock, so what it shows of it is the same each run
  H.wallMs = () => (shotAt >= 0 ? 1790000000000 + clock : Date.now());
  // its zone (@hostapi.utc_offset_min): a run to a declared moment's UTC, as its day is its own
  H.utcOffsetMin = (ms) => (shotAt >= 0 ? 0 : -new Date(ms).getTimezoneOffset());

  // ---- files picked (packages/hostapi/src/pick.pion): the page's file input, its answer told as outside kind 3 ----
  // H.pickStart(kind): 1 photos, 2 files, 3 a photo taken now (the camera, where the browser has one), 4 folder
  // (webkitdirectory: returns nested files with webkitRelativePath preserved), +16: one too big to read whole held
  // here instead (its File, H.heldFile: what the page's core reads it from as it goes up).
  // Opened from the press that asked (the browser lets a page open its picker only so: a frame after it is still in
  // that press's grace). Called off: none picked.
  const OUTSIDE_PICK = 3, HOLD_OVER = 16 * 1024 * 1024;
  const picks = new Map(), heldFiles = new Map();
  let nextPick = 1, nextHeld = 1;
  H.pickStart = (kind) => {
    const k = kind & 15, hold = (kind & 16) !== 0;
    if (k < 1 || k > 4) return 0;
    const id = nextPick++;
    const input = document.createElement('input');
    input.type = 'file';
    input.multiple = k !== 3;
    if (k === 1) input.accept = 'image/*,video/*';
    if (k === 3) { input.accept = 'image/*'; input.capture = 'environment'; }
    if (k === 4) { input.webkitdirectory = true; input.directory = true; }
    const pick = { state: 0, files: [], heldIds: [], taken: false, cancelled: false };
    picks.set(id, pick);
    const done = (files, heldIds = []) => {
      if (pick.cancelled || picks.get(id) !== pick) {
        for (const h of heldIds) heldFiles.delete(h);
        return;
      }
      if (pick.state !== 0) return;
      pick.files = files;
      pick.heldIds = heldIds;
      pick.state = 1;
      tellPick(id, pick);
      H.requestFrame();
    };
    input.addEventListener('cancel', () => done([]));
    input.addEventListener('change', async () => {
      const out = [], heldIds = [];
      for (const f of input.files || []) {
        if (pick.cancelled) break;
        const name = (k === 4 && f.webkitRelativePath) ? f.webkitRelativePath : f.name;
        if (hold && f.size > HOLD_OVER) {
          const h = nextHeld++;
          heldFiles.set(h, f);
          heldIds.push(h);
          out.push({ name, bytes: new Uint8Array(0), info: `${h}\t${f.size}\t` });
        } else {
          try { out.push({ name, bytes: new Uint8Array(await f.arrayBuffer()), info: `0\t${f.size}\t` }); } catch (e) { /* unreadable: left out */ }
        }
      }
      done(out, heldIds);
    });
    input.click();
    return id;
  };
  H.pickState = (id) => {
    const p = picks.get(id);
    if (!p) return -1;
    // (a drop's files, asked for: read from now, H.dropFiles)
    if (p.drop) dropRead(id, p);
    return p.state;
  };
  H.pickCount = (id) => picks.get(id)?.files.length || 0;
  H.pickName = (id, i) => picks.get(id)?.files[i]?.name || '';
  H.pickBytes = (id, i) => picks.get(id)?.files[i]?.bytes || new Uint8Array(0);
  H.pickInfo = (id, i) => {
    const p = picks.get(id);
    if (!p) return '';
    p.taken = true;
    return p.files[i]?.info || '';
  };
  H.pickEnd = (id) => {
    const p = picks.get(id);
    if (p) {
      p.cancelled = true;
      p.drop = null;
      dropsUnread.delete(id);
      if (!p.taken) {
        for (const h of p.heldIds) heldFiles.delete(h);
      }
      // (what a drop being read has read so far, let go now, not as its read under way ends)
      if (p.reading) p.reading.length = 0;
      if (p.list) { p.list.length = 0; p.list = null; }
      if (!p.taken) p.files = [];
    }
    picks.delete(id);
  };
  // A pick answered, told to the app (outside kind 3) once the event loop comes back to it: not where it was let go
  // meanwhile (H.pickEnd: taken at once, as a drop whose files are all held is, or forgotten). Each pick is answered
  // once (its state set to 1 once), so nothing is kept to tell it twice (tell's `told` grows by each id it is given).
  function tellPick(id, pick) {
    if (!outside) return;
    queueMicrotask(() => {
      if (stopped || !outside || pick.cancelled || picks.get(id) !== pick) return;
      outside(OUTSIDE_PICK, id, 1);
    });
  }
  // The page's app stopped (H.stop): every pick and drop let go, what they read or held with them.
  function picksAllEnd() {
    for (const p of picks.values()) {
      p.cancelled = true;
      p.drop = null;
      p.files = [];
      if (p.reading) p.reading.length = 0;
      if (p.list) { p.list.length = 0; p.list = null; }
    }
    picks.clear();
    heldFiles.clear();
    dropsUnread.clear();
    dropHoldOver = HOLD_OVER;
  }
  // a file held (Picked.held) taken by whoever sends it up: its File, let go here
  H.heldFile = (h) => { const f = heldFiles.get(h); heldFiles.delete(h); return f || null; };
  H.pickRelease = (h) => { heldFiles.delete(h); };

  // ---- files let go on a window from outside (packages/ui/src/drop.pion's `invar.drop`, hostapi::dropped_pick) ----
  // H.dropFiles(dataTransfer): the files of a drop as a pick of its own, made at once, in the drop's event (so the
  // `invar.drop` naming it goes in the same turn, and what is under the drop is what takes it), its id (0: no file in
  // it). Read only once the app first asks how it goes (H.pickState: dropped_pick, as a box takes them as files,
  // Ctx::on_files), as macOS's and Windows' hosts do: one nothing takes is let go (H.pickEnd: forget_dropped) with
  // nothing of it read. Folders are left out (the browser gives a folder's entry, not its files, and reading it fails);
  // a file empty of bytes is kept. At most DROP_MOST files of a drop; one over HOLD_OVER (or the app's own limit:
  // H.setDropInlineLimit), or once DROP_INLINE_MOST of a drop's bytes are read, held here as a pick's with hold
  // (Picked.held, H.heldFile): the page's memory never asked for more than that by a drop. At most DROP_UNREAD drops wait unread (a page whose app never takes `invar.drop`):
  // the oldest let go as another comes, as win_files.h's pool does.
  const DROP_MOST = 50, DROP_INLINE_MOST = 256 * 1024 * 1024, DROP_UNREAD = 32;
  // H.setDropInlineLimit(bytes) (hostapi::set_drop_inline_limit): how big a dropped file is read whole, past which it is
  // held (HOLD_OVER till told; below 0, or not a number: HOLD_OVER again; 0: every file held, one empty of bytes too; at most DROP_INLINE_MOST).
  // A drop's alone: H.pickStart's hold stays at HOLD_OVER. Back to HOLD_OVER as the app stops (H.stop).
  let dropHoldOver = HOLD_OVER;
  H.setDropInlineLimit = (bytes) => {
    const n = Number(bytes);
    dropHoldOver = !Number.isFinite(n) || n < 0 ? HOLD_OVER : Math.min(Math.floor(n), DROP_INLINE_MOST);
  };
  H.dropInlineLimit = () => dropHoldOver;
  const dropsUnread = new Set();
  const dropList = (dt) => {
    const out = [];
    if (!dt) return out;
    const items = dt.items ? Array.from(dt.items) : [];
    const entryOf = (it) => (typeof it.webkitGetAsEntry === 'function' ? it.webkitGetAsEntry()
      : typeof it.getAsEntry === 'function' ? it.getAsEntry() : undefined);
    const byEntry = items.length > 0 && items.every((it) => it.kind !== 'file' ||
      typeof it.webkitGetAsEntry === 'function' || typeof it.getAsEntry === 'function');
    if (byEntry) {
      for (const it of items) {
        if (out.length >= DROP_MOST) break;
        if (it.kind !== 'file') continue;
        let entry = null;
        try { entry = entryOf(it); } catch (e) { entry = null; }
        if (entry && entry.isDirectory === true) continue;
        let f = null;
        try { f = typeof it.getAsFile === 'function' ? it.getAsFile() : null; } catch (e) { f = null; }
        if (f) out.push(f);
      }
      return out;
    }
    // (no entries to tell a folder by: the drop's files as the browser lists them, a folder among them failing to
    // be read and so left out as dropRead reads it)
    for (const f of Array.from(dt.files || [])) {
      if (out.length >= DROP_MOST) break;
      if (f) out.push(f);
    }
    return out;
  };
  H.dropFiles = (dt) => {
    if (stopped) return 0;
    const list = dropList(dt);
    if (list.length === 0) return 0;
    while (dropsUnread.size >= DROP_UNREAD) H.pickEnd(dropsUnread.values().next().value);
    const id = nextPick++;
    picks.set(id, { state: 0, files: [], heldIds: [], taken: false, cancelled: false, drop: list });
    dropsUnread.add(id);
    return id;
  };
  const dropRead = async (id, pick) => {
    // (the files still to read kept on the pick too, each let go of as it is taken up: letting the pick go mid-read
    // (H.pickEnd, H.stop) empties it, so none waiting behind the one being read is kept by this read)
    const list = pick.list = pick.drop;
    pick.drop = null;
    dropsUnread.delete(id);
    // (what is read and held so far kept on the pick itself, so that letting it go mid-read (H.pickEnd, H.stop) lets
    // all of it go at once)
    const out = pick.reading = [], heldIds = pick.heldIds;
    let inline = 0;
    const hold = (f, name) => {
      const h = nextHeld++;
      heldFiles.set(h, f);
      heldIds.push(h);
      out.push({ name, bytes: new Uint8Array(0), info: `${h}\t${f.size}\t` });
    };
    for (let i = 0; i < list.length; i++) {
      if (pick.cancelled || stopped) break;
      const f = list[i];
      list[i] = null;
      const name = String(f.name || '');
      const size = Number(f.size) || 0;
      if (dropHoldOver === 0 || size > dropHoldOver || inline + size > DROP_INLINE_MOST) { hold(f, name); continue; }
      try {
        const bytes = new Uint8Array(await f.arrayBuffer());
        if (pick.cancelled || stopped) break;
        inline += bytes.length;
        out.push({ name, bytes, info: `0\t${bytes.length}\t` });
      } catch (e) { /* unreadable (a folder without entries to say so): left out */ }
    }
    pick.reading = null;
    pick.list = null;
    if (pick.cancelled || stopped || picks.get(id) !== pick) {
      for (const h of heldIds) heldFiles.delete(h);
      return;
    }
    pick.files = out;
    pick.state = 1;
    tellPick(id, pick);
    H.requestFrame();
  };

  // ---- files kept on the device (packages/hostapi/src/keep.pion): the browser's download ----
  // All three ways (1 Downloads, 2 Choose, 3 Photos) are the browser's download: where it goes, and whether it asks,
  // is the browser's. Each part appended is a Blob of its own at once, which copies its bytes (what is given may be a
  // view of the app's memory, used again after the call), so the browser holds them, not this page's heap; `finish`
  // makes one Blob of them all and clicks an <a download> on its URL. Kept (1) once that click is made, where being the
  // file's name: the browser tells a page neither where it put it nor whether it numbered the name. The URL is revoked
  // as a later keep finishes a minute or more after its click (keptUrlMs), or as the page goes: never sooner (a
  // download whose URL goes before the browser has read it is cancelled: FileSaver.js waits 40 s for Safari's sake;
  // several files chosen finish frames apart), and on no timer (detlint's host-delay); till then the browser holds
  // what was kept last. States: 0 keeping, 1 kept, 2 called off, 3 failed.
  const keeps = new Map(), keptUrls = [], keptUrlMs = 60000;
  let nextKeep = 1;
  const revokeKept = (all) => {
    for (let i = keptUrls.length - 1; i >= 0; i--) {
      if (!all && performance.now() - keptUrls[i].at < keptUrlMs) continue;
      try { URL.revokeObjectURL(keptUrls[i].url); } catch (e) { /* gone already */ }
      keptUrls.splice(i, 1);
    }
  };
  window.addEventListener('pagehide', () => revokeKept(true));
  // (as the `download` attribute takes it: no folder, nothing unprintable, never empty)
  const keepName = (name) => String(name || '').replace(/[\/\\]/g, '_').replace(/[\u0000-\u001f\u007f]/g, '').trim() || 'download';
  // Way 4 (@hostapi.pick_save_path, only where to save): none here (a page is told no path), 0: nothing made.
  H.keepBegin = (name, mime, way) => {
    if ((way | 0) === 4) return 0;
    const id = nextKeep++;
    keeps.set(id, { name: keepName(name), mime: String(mime || ''), way, parts: [], state: 0 });
    return id;
  };
  H.keepAppend = (id, bytes) => {
    const k = keeps.get(id);
    if (!k || k.state !== 0 || k.finished) return 0;
    try {
      k.parts.push(new Blob([bytes]));
      return 1;
    } catch (e) {
      k.state = 3;
      k.parts = [];
      H.requestFrame();
      return 0;
    }
  };
  H.keepFinish = (id) => {
    const k = keeps.get(id);
    if (!k || k.state !== 0 || k.finished) return;
    k.finished = true;
    revokeKept(false);
    try {
      const url = URL.createObjectURL(new Blob(k.parts, { type: k.mime || 'application/octet-stream' }));
      keptUrls.push({ url, at: performance.now() });
      const a = document.createElement('a');
      a.href = url;
      a.download = k.name;
      a.rel = 'noopener';
      a.style.display = 'none';
      // (in the document as it is clicked: an older Firefox clicked none that was not)
      document.body.appendChild(a);
      a.click();
      a.remove();
      k.state = 1;
    } catch (e) {
      H.log('keep a file (name of ' + String(k.name).length + '): ' + (e && e.name ? e.name : 'failed'));
      k.state = 3;
    }
    k.parts = [];
    H.requestFrame();
  };
  H.keepState = (id) => { const k = keeps.get(id); return k ? k.state : 3; };
  H.keepWhere = (id) => { const k = keeps.get(id); return k && k.state === 1 ? k.name : ''; };
  // forgotten; one not finished called off, its parts let go
  H.keepEnd = (id) => { keeps.delete(id); };

  // ---- the page shown and in front (packages/host_web/src/host_web.pion set_app_state): 1 its tab shown, | 2 it has the focus ----
  // Any window of the run's (the page, or a popup beside it: H.windowsNow); told too as only which of them is shown or
  // has the focus changes (H.windows' 8, each window's own; H.windowsSaid), the app's the same said again.
  H.setAppState = (f) => {
    let was = -1, wasEach = '';
    const tellState = () => {
      if (stopped) return;
      // (the app's: any window of the run's, the page or a popup beside it, as the desktops' hosts have it)
      const now = H.windowsNow ? H.windowsNow()
        : (document.visibilityState === 'visible' ? 1 : 0) | (document.hasFocus() ? 2 : 0);
      const each = H.windowsSaid ? H.windowsSaid() : '';
      if (now === was && each === wasEach) return;
      was = now;
      wasEach = each;
      f(now);
      H.requestFrame();
    };
    H.tellState = tellState;
    document.addEventListener('visibilitychange', tellState);
    window.addEventListener('focus', tellState);
    window.addEventListener('blur', tellState);
    window.addEventListener('pageshow', tellState);
    queueMicrotask(tellState);
  };

  // ---- notifications (packages/hostapi/src/notify.pion): the browser's, while the page is open ----
  // One per tag (the browser replaces one of the same tag); a click brings the page to the front and gives `opens` to
  // the app (noticeText(0), once). Asked only from a press, as the browser lets a page ask. Pushes while no page is
  // open are the page's own (its service worker): it says its subscription as H.pushToken and its kind as
  // H.pushService (noticeText(1), (2)), and a push's notification clicked as H.noticeTapped(opens).
  const notices = new Map();
  let noticeOpened = '', noticeAnswer = -1;
  H.pushToken = '';
  H.pushService = '';
  H.noticeTapped = (opens) => { noticeOpened = String(opens); H.requestFrame(); };
  const canNotify = () => typeof Notification !== 'undefined';
  // One not shown, said on the log: its words only where a test drives the page (navigator.webdriver, as LOGS_MOST),
  // which checks one by them; else its tag and how long its title and body are (UTF-16 code units), as they are the
  // person's.
  const noticeSaid = (tag, title, body) => typeof navigator !== 'undefined' && navigator.webdriver
    ? 'NOTICE ' + tag + '\t' + title + '\t' + body
    : 'NOTICE ' + tag + '\ttitle=' + String(title).length + '\tbody=' + String(body).length;
  H.noticeShow = (channel, tag, title, body, opens, silent) => {
    if (!canNotify() || Notification.permission !== 'granted') { H.log(noticeSaid(tag, title, body)); return; }
    try {
      const n = new Notification(title, silent ? { body, tag: tag || undefined, silent: true } : { body, tag: tag || undefined });
      n.onclick = () => { window.focus(); n.close(); H.noticeTapped(opens); };
      if (tag) { notices.get(tag)?.close(); notices.set(tag, n); }
    } catch (e) { H.log(noticeSaid(tag, title, body)); }
  };
  H.noticeCancel = (tag) => { notices.get(tag)?.close(); notices.delete(tag); };
  // 0 what the browser lets the page show (1 granted, 2 denied, 4 default: never answered, and its prompt shown each
  // time it is asked, a prompt put away leaving it so: hostapi's "default", never "ask", which the app must remember
  // having asked); 1 ask (1: asked); 2 the answer (1 yes, 0 no or put away, -1 none yet); 3 its settings (none a page
  // opens); 4 a badge on the app's icon (none)
  H.noticeState = (what) => {
    if (!canNotify()) return what === 2 ? -1 : 0;
    if (what === 0) return Notification.permission === 'granted' ? 1 : Notification.permission === 'denied' ? 2 : 4;
    if (what === 1) {
      if (Notification.permission !== 'default') return 0;
      noticeAnswer = -1;
      Notification.requestPermission().then((p) => { noticeAnswer = p === 'granted' ? 1 : 0; H.requestFrame(); }, () => { noticeAnswer = 0; H.requestFrame(); });
      return 1;
    }
    if (what === 2) { const a = noticeAnswer; if (a !== -1) noticeAnswer = -1; return a; }
    return 0;
  };
  H.noticeText = (what) => {
    if (what === 1) return H.pushToken;
    if (what === 2) return H.pushToken ? H.pushService : '';
    if (what !== 0) return '';
    const o = noticeOpened;
    noticeOpened = '';
    return o;
  };

  // ---- messages from outside the frames (packages/ui/src/messages.pion; Invar's mb_post on the native hosts) ----
  // H.post(channel, json, bytes?): kept, the app told from the event loop, between frames (outside(OUTSIDE_POSTED):
  // ui's messages_between, as the Mac's host tells it), which takes all that came in their order, what changes only
  // signals then, and asks for a frame only where something is left for one. Never taken as a frame begins: there the
  // frame has read what it does again before what came is taken, and a change only the window's tree reads went
  // unseen till something else built the frame whole (2026-11-11).
  const posted = [];
  let postTaken = [], postCur = null;
  const postUtf8Encoder = typeof TextEncoder === 'function' ? new TextEncoder() : null;
  const postUtf8Len = (s) => {
    if (!s) return 0;
    if (postUtf8Encoder) return postUtf8Encoder.encode(s).length;
    let n = 0;
    for (let i = 0; i < s.length; i++) {
      const c = s.charCodeAt(i);
      if (c < 0x80) n += 1;
      else if (c < 0x800) n += 2;
      else if (c >= 0xd800 && c <= 0xdbff && i + 1 < s.length) { n += 4; i++; }
      else n += 3;
    }
    return n;
  };
  H.post = (channel, json, bytes) => {
    if (stopped || !channel) return;
    const first = posted.length === 0;
    const ch = String(channel);
    const js = String(json);
    const bs = bytes ? new Uint8Array(bytes) : new Uint8Array(0);
    posted.push([ch, js, bs, postUtf8Len(ch) + postUtf8Len(js) + bs.length]);
    if (!first) return;
    if (outside) queueMicrotask(() => { if (!stopped) outside(OUTSIDE_POSTED, 0, 0); });
    else H.requestFrame();
  };
  H.postTake = () => {
    if (posted.length > 0) postTaken = postTaken.concat(posted.splice(0));
    return postTaken.length;
  };
  H.postPeekBytes = () => {
    if (postTaken.length === 0) return -1;
    return postTaken[0][3];
  };
  H.postNext = () => {
    postCur = postTaken.shift() || null;
    return postCur ? postCur[0] : '';
  };
  H.postJson = () => (postCur ? postCur[1] : '');
  H.postBytes = () => (postCur ? postCur[2] : new Uint8Array(0));
  H.postDrop = (channel) => {
    const ch = String(channel || '');
    let w = 0;
    for (let i = 0; i < posted.length; i++) {
      if (posted[i][0] !== ch) posted[w++] = posted[i];
    }
    posted.length = w;
    postTaken = postTaken.filter((m) => m[0] !== ch);
  };
  H.autoLaunch = () => false;
  H.setAutoLaunch = () => false;
  H.hotkeySet = () => false;
  H.hotkeyClear = () => {};

  // ---- what the app awaits of the host (packages/ui/src/hostcall.pion) ----
  // The app is told (outside(kind, id, state)) as the work it asked for is done: kind 1 an image decoded (id: the
  // image), 2 a native view ready (a page loaded, a video's first frame showable); state 1 done, -1 failed, once an
  // item; and (a view, 0) each time it waits on the app instead (a player's read asked of it): not the host's work
  // until the app answers. Always from the event loop, never inside a call of the app's (a frame, a read answered).
  // Each frame says at its end how many of its asks the host has not answered and what they are: a run to a declared
  // moment (shot_at) keeps its clock still while any is.
  // its kinds, named as ui's outside_* (packages/ui/src/00_init_order.pion) (this host has no picker, gallery, marks or update; a frame
  // of a video at a given moment is the one it shows, there at once; the one it shows, as a JPEG, once that is encoded)
  const OUTSIDE_IMAGE = 1, OUTSIDE_VIEW = 2, OUTSIDE_GRAB = 6, OUTSIDE_CLIP = 9, OUTSIDE_POSTED = 11, OUTSIDE_STOOD = 13;
  const OUTSIDE_SPACE = 18; // Hardware Space, state 1 down or 0 released.
  const OUTSIDE_KEY_UP = 19; // Hardware/logical key release, id = key code, state = modifiers.
  const OUTSIDE_MIC = 20; // Live microphone state or amplitude update, id = state, state = seq.
  const OUTSIDE_TILT = 21; // Device orientation / tilt state or angle update, id = state, state = seq.
  const OUTSIDE_GPU_RESET = 22; // Offscreen GPU surfaces/contexts reset (e.g. WebGL contextRestored).
  const OUTSIDE_PDF = 23; // Async PDF document open settled (id = doc, state = 1 ready / -1 failed).
  const OUTSIDE_LAYER_READ = 26; // Async GPU layer RGBA readback settled (id = reqId, state = byteLength or -1).
  const OUTSIDE_MIDI = 25; // MIDI messages queued, inputs plugged in/out or MIDI state changed, id = state, state = inputs seq.
  let outside = null, awaiting = 0, why = '';
  const told = new Set();
  H.setOutside = (f) => { outside = f; return true; };
  H.frameAwaiting = (n, what) => { awaiting = n; why = what; };
  function tell(kind, id, state) {
    if (stopped || !outside) return;
    if (state !== 0) {
      const k = kind + ':' + id;
      if (told.has(k)) return;
      told.add(k);
    }
    queueMicrotask(() => { if (!stopped && outside) outside(kind, id, state); });
  }
  function resize() {
    resizeOnly();
    // (what text keeps forgotten between frames, never in one: textSweep)
    textSweep();
  }
  function resizeOnly() {
    const scale = hostWin.devicePixelRatio || 1;
    let dprChanged = false;
    if (scale !== dpr) {
      dpr = scale;
      dprChanged = true;
      // Glyph pictures in the atlas were rasterized at the old scale. The UI keeps their boxes and atlas places until
      // the generation changes, so it must draw and place them again before presenting a frame at the new scale.
      textChanged();
      sizeDirty = true;
    }
    // The observer marks the size dirty only when it changes. On older browsers without one, measure each frame as
    // before. A fractional CSS size matters at browser zoom: clientWidth/clientHeight round it too early.
    if (!sizeDirty && sizeObserver) return;
    sizeDirty = false;
    const rect = canvas.getBoundingClientRect();
    rectLeft = rect.left;
    rectTop = rect.top;
    rectValid = true;
    const cssChanged = cssW !== rect.width || cssH !== rect.height;
    cssW = rect.width;
    cssH = rect.height;
    const w = Math.round(cssW * dpr), h = Math.round(cssH * dpr);
    const physChanged = canvas.width !== w || canvas.height !== h;
    if (physChanged) {
      canvas.width = w;
      canvas.height = h;
    }
    if (activeBackendKind === 'webgpu' && wgpuWin && (dprChanged || cssChanged || physChanged)) {
      wgpuWin.cvOk = false;
      wgpuWin.swapOk = false;
      lastKept = false;
    } else if (dprChanged || cssChanged || physChanged) {
      // (another scale can come with as many pixels: what cv holds is drawn at the old one)
      cvOk = false;
    }
    // (the system's bars as the page's size changes: a phone turned, a window moved)
    if (barsSetUp && winActive === 0) barsNow();
  }

  // ---- WebGL2 renderer ----
  // Shared vertex-shader body builder so VS and VS_AD stay in lockstep on geometry, grow, rotation, and fades.
  const VS = `#version 300 es
${makeVSBody('', '')}`;
  function makeVSBody(adDecls, adBlock) {
    const dynamicKind = 'int kind = int(a_p.y + 0.5);';
    return `  layout(location=0) in vec3 a_quad;
  // (an instance's 16 vec4 a row of 16 texels of u_inst, 64 instances to a row: one attribute, well within WebGL2's 16)
  uniform highp sampler2D u_inst;
  uniform int u_base_inst;
  vec4 a_rect, a_p, a_color, a_c2, a_clip, a_pad, a_rc, a_rs, a_rot, a_rr, a_oclip, a_orc, a_ors, a_fade, a_fadex, a_rclip;
  uniform vec2 u_vp;
  uniform float u_scale;
  uniform vec2 u_origin;
  uniform vec4 u_gb;${adDecls}
  flat out vec4 v_rot;
  flat out vec4 v_rect; flat out vec4 v_packed; flat out vec4 v_color; flat out vec4 v_c2; flat out vec4 v_clip; flat out vec4 v_pad;
  flat out vec4 v_rc; flat out vec4 v_rr; flat out vec4 v_oclip; flat out vec4 v_orc;
  // (both rounded rects' corners' smoothness, -1 to 1, a corner's two in one: 14 varyings, gl_FragCoord the 15th)
  flat out uvec4 v_rs_ors;
  flat out vec4 v_rclip;
  // how far each pixel is into its fades (scene.pion 52-59: from its left, top, right, foot; 1 and past: whole), worked
  // out where it is drawn at its corners and taken across it as it goes straight
  out vec4 v_ramp;
  // A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,
  // it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s
  // where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).
  highp float mb_qpx(highp float c, highp float s) {
    highp float p = c * s;
    if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;
    return floor(p * 64.0 + 0.5) / 64.0;
  }
  void main() {
    int inst_i = u_base_inst + gl_InstanceID;
    ivec2 inst_at = ivec2((inst_i & 63) << 4, inst_i >> 6);
    a_rect = texelFetch(u_inst, inst_at, 0);
    a_p = texelFetch(u_inst, inst_at + ivec2(1, 0), 0);
    a_color = texelFetch(u_inst, inst_at + ivec2(2, 0), 0);
    a_c2 = texelFetch(u_inst, inst_at + ivec2(3, 0), 0);
    a_clip = texelFetch(u_inst, inst_at + ivec2(4, 0), 0);
    a_pad = texelFetch(u_inst, inst_at + ivec2(5, 0), 0);
    a_rc = texelFetch(u_inst, inst_at + ivec2(6, 0), 0);
    a_rs = texelFetch(u_inst, inst_at + ivec2(7, 0), 0);
    a_rot = texelFetch(u_inst, inst_at + ivec2(8, 0), 0);
    a_rr = texelFetch(u_inst, inst_at + ivec2(9, 0), 0);
    a_oclip = texelFetch(u_inst, inst_at + ivec2(10, 0), 0);
    a_orc = texelFetch(u_inst, inst_at + ivec2(11, 0), 0);
    a_ors = texelFetch(u_inst, inst_at + ivec2(12, 0), 0);
    a_fade = texelFetch(u_inst, inst_at + ivec2(13, 0), 0);
    a_fadex = texelFetch(u_inst, inst_at + ivec2(14, 0), 0);
    a_rclip = texelFetch(u_inst, inst_at + ivec2(15, 0), 0);
    int vid = int(a_quad.z + 0.5);
    vec2 corner = a_quad.xy;
    ${adBlock ? `#ifdef MB_VERTEX_KIND
    const int kind = MB_VERTEX_KIND;
    #else
    ${dynamicKind}
    #endif` : dynamicKind}
    bool merged_liquid = kind == 6 && a_pad.w > 0.0;
    bool tail_05 = (kind == 0 || kind == 5) && a_pad.w < -0.5 && a_pad.y == 0.0 && a_pad.z == 0.0;
    float grow = kind == 2 ? (a_p.w * 3.0 + (a_pad.x <= -2.5 ? 14.0 : 2.0)) : (kind == 6 && a_pad.w <= 0.0) ? ((a_pad.w <= -2.5) ? 14.0 : ((a_pad.w < -0.5) ? 9.0 : 2.0)) : (tail_05 ? ((a_pad.w <= -2.5) ? 14.0 : 9.0) : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0 : 0.0));
    vec2 pos = a_rect.xy - grow + corner * (a_rect.zw + 2.0 * grow);
    if (merged_liquid) pos = mix(u_gb.xy, u_gb.zw, corner);
    // turned (scene.pion 32-35): drawn turned about its point; fragment recovers exact p/cp from gl_FragCoord
    vec2 at = pos;
    // Without rotation, carry the rounded pixel origin in the unused pivot (a 64th of a pixel, mb_qpx). The stage
    // boundary prevents FMA.
    vec4 vrot = vec4(0.0, 0.0, kind != 17 && !merged_liquid ? vec2(mb_qpx(a_rect.x, u_scale), mb_qpx(a_rect.y, u_scale)) : a_rect.xy * u_scale);
    float pw = 1.0;
    vec2 pq = vec2(0.0);
    if (kind == 17) {
      at = (vid == 0) ? a_rot.xy : ((vid == 1 || vid == 4) ? a_rot.zw : ((vid == 2 || vid == 3) ? a_rr.xy : a_rr.zw));
      pw = max((vid == 0) ? a_fade.x : ((vid == 1 || vid == 4) ? a_fade.y : ((vid == 2 || vid == 3) ? a_fade.z : a_fade.w)), 1e-4);
      float lpad = max(a_pad.y, 0.0);
      pq = vec2(-lpad, -lpad) + corner * (a_p.zw + 2.0 * lpad);
    } else if (a_rot.x != 0.0) {
      float c = cos(a_rot.x), s = sin(a_rot.x);
      vec2 d = pos - a_rot.yz;
      at = a_rot.yz + vec2(c * d.x - s * d.y, s * d.x + c * d.y);
      float k = a_rot.w > 0.5 ? 2.0 : 1.0;
      vrot = vec4(c * k, s * k, a_rot.yz);
    }
    vec2 rel = at - u_origin;
    vec2 ndc = vec2(rel.x / u_vp.x * 2.0 - 1.0, 1.0 - rel.y / u_vp.y * 2.0);
    vec4 rc = a_rc;
    vec4 orc = a_orc;
    bool off_clip = false;
    if (a_rot.x == 0.0 && kind != 17 && !merged_liquid) {
      vec2 p0 = a_rect.xy - grow;
      vec2 p1 = a_rect.xy + a_rect.zw + grow;
      vec2 qlo = min(p0, p1);
      vec2 qhi = max(p0, p1);
      // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)
      float ep = max(1.5, 0.5 * u_scale + 1.0) / max(u_scale, 1.0e-6);
      bool rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;
      vec2 r_hi = max(a_rclip.zw, a_rclip.xy);
      if (a_clip.z < a_clip.x || a_clip.w < a_clip.y ||
          qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||
          qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep ||
          (rc_pos && (qhi.x < a_rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < a_rclip.y - ep || qlo.y > r_hi.y + ep))) {
        off_clip = true;
      } else {
        if (rc_pos && !(kind == 4 && a_pad.z > 0.5) &&
            qlo.x >= a_rclip.x + ep && qlo.y >= a_rclip.y + ep &&
            qhi.x <= a_rclip.z - ep && qhi.y <= a_rclip.w - ep) {
          vec4 lim = rc * mix(vec4(1.75), vec4(1.25), step(vec4(1.0), a_rs)) + 1.0;
          if (!(qlo.x < a_rclip.x + lim.x && qlo.y < a_rclip.y + lim.x)) rc.x = 0.0;
          if (!(qhi.x > a_rclip.z - lim.y && qlo.y < a_rclip.y + lim.y)) rc.y = 0.0;
          if (!(qhi.x > a_rclip.z - lim.z && qhi.y > a_rclip.w - lim.z)) rc.z = 0.0;
          if (!(qlo.x < a_rclip.x + lim.w && qhi.y > a_rclip.w - lim.w)) rc.w = 0.0;
        }
        if (min(min(orc.x, orc.y), min(orc.z, orc.w)) >= 0.0 &&
            max(max(orc.x, orc.y), max(orc.z, orc.w)) > 0.0 &&
            qlo.x >= a_oclip.x + ep && qlo.y >= a_oclip.y + ep &&
            qhi.x <= a_oclip.z - ep && qhi.y <= a_oclip.w - ep) {
          vec4 olim = orc * mix(vec4(1.75), vec4(1.25), step(vec4(1.0), a_ors)) + 1.0;
          if (!(qlo.x < a_oclip.x + olim.x && qlo.y < a_oclip.y + olim.x)) orc.x = 0.0;
          if (!(qhi.x > a_oclip.z - olim.y && qlo.y < a_oclip.y + olim.y)) orc.y = 0.0;
          if (!(qhi.x > a_oclip.z - olim.z && qhi.y > a_oclip.w - olim.z)) orc.z = 0.0;
          if (!(qlo.x < a_oclip.x + olim.w && qhi.y > a_oclip.w - olim.w)) orc.w = 0.0;
        }
      }
    }
    gl_Position = off_clip ? vec4(2.0, 2.0, 2.0, 1.0) : vec4(ndc * pw, 0.0, pw);
    v_rot = vrot;
    vec4 v_p = a_p;
    v_rect = a_rect; v_color = a_color; v_c2 = a_c2; v_clip = a_clip; v_pad = a_pad; v_rc = rc; v_rr = a_rr;${adBlock}
    v_rclip = a_rclip;
    // (a glyph's or shape tile's p.x: how it is turned, for its texels taken whole where it is not;
    // for kind 1, preserve horizontal gradient flag a_p.x in v_p.w before overwriting v_p.x)
    if (kind == 1) v_p.w = a_p.x;
    if (kind == 1 || kind == 3 || kind == 7 || kind == 11) v_p.x = a_rot.x;
    if (kind == 4 && a_pad.z > 0.5) v_pad.x = a_rot.w;
    v_oclip = a_oclip; v_orc = orc;
    v_rs_ors = uvec4(packSnorm2x16(vec2(a_rs.x, a_ors.x)), packSnorm2x16(vec2(a_rs.y, a_ors.y)),
                     packSnorm2x16(vec2(a_rs.z, a_ors.z)), packSnorm2x16(vec2(a_rs.w, a_ors.w)));
    // Leave a varying slot for gl_FragCoord. Kinds are below 32, so adding the four
    // fade flags after the adaptive rewrite preserves even 6.25 exactly.
    float fade_mask = (a_fadex.y < 0.0 ? 1.0 : 0.0) + (a_fade.y < 0.0 ? 2.0 : 0.0)
                    + (a_fadex.w < 0.0 ? 4.0 : 0.0) + (a_fade.w < 0.0 ? 8.0 : 0.0);
    v_packed = v_p;
    v_packed.y += fade_mask * 32.0;
    if (kind == 17) {
      v_rr = a_fadex;
      v_ramp = vec4(pq, 0.0, 0.0);
    } else {
      vec2 cq = a_rot.w > 0.5 ? at : pos;
      v_ramp = vec4(a_fadex.y != 0.0 ? (cq.x - a_fadex.x) / abs(a_fadex.y) : 2.0, a_fade.y != 0.0 ? (cq.y - a_fade.x) / abs(a_fade.y) : 2.0,
        a_fadex.w != 0.0 ? (a_fadex.z - cq.x) / abs(a_fadex.w) : 2.0, a_fade.w != 0.0 ? (a_fade.z - cq.y) / abs(a_fade.w) : 2.0);
    }
  }`;
  }
  const CORNERS = `
  // corner.sl begin (scripts/chk corner-sl: not edited here)
  #define float2 vec2
  #define float4 vec4
  // smooth.pion's corners for the renderers; scripts/chk corner-sl makes corner_sl.h and web/host.js from it.
  //
  // How smooth a corner of radius r is where room is half its box's shorter side: 0 a circle's or a capsule's end, 1
  // superellipse(1.5) over r a quarter longer; between, as far as the room goes.
  float mb_smoothness(float r, float room) {
    return r <= 0.0 ? 0.0 : clamp((room - r) / (0.25 * r), 0.0, 1.0);
  }
  // How much of its curve a capsule's end has room for along a side of half ha.
  float mb_capsule_room(float ha, float rr) {
    return min((ha - rr) / (0.4 * rr), 1.0);
  }
  // A capsule's end as Apple draws one (smooth.pion capsule_ease): how much further in than the circle it lies, in r, u r
  // from the tip, k the share of the room the curve takes along the edge the box has (mb_capsule_room); an octic from the circle's height and
  // first three rates of change at 1 - 0.675 k to the edge's at 1 + 0.4 k, with k^2.5 t^4 (1 - t)^4: how much it bends
  // never jumps or turns at once.
  float mb_capsule_ease(float u, float k) {
    float u0 = 1.0 - 0.675 * k;
    float u1 = 1.0 + 0.4 * k;
    if (k <= 0.0 || u <= u0 || u >= u1) return 0.0;
    float h = u1 - u0;
    float t = (u - u0) / h;
    float t2 = t * t;
    float t3 = t2 * t;
    float t4 = t3 * t;
    float m = 1.0 - t;
    float m2 = m * m;
    float s = sqrt(u0 * (2.0 - u0));
    float v = 1.0 - u0;
    float s3 = s * s * s;
    float c0 = 1.0 - s;
    float c1 = -v / s * h;
    float c2 = h * h / s3;
    float c3 = -3.0 * v * h * h * h / (s3 * s * s);
    float w0 = 1.0 - t4 * (35.0 - 84.0 * t + 70.0 * t2 - 20.0 * t3);
    float w1 = t - t4 * (20.0 - 45.0 * t + 36.0 * t2 - 10.0 * t3);
    float w2 = (t2 - t4 * (10.0 - 20.0 * t + 15.0 * t2 - 4.0 * t3)) / 2.0;
    float w3 = (t3 - t4 * (4.0 - 6.0 * t + 4.0 * t2 - t3)) / 6.0;
    float eased = c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3 + k * k * sqrt(k) * t4 * m2 * m2;
    float circ = u < 1.0 ? 1.0 - sqrt(u * (2.0 - u)) : 0.0;
    return eased - circ;
  }
  #ifndef MB_CORNER_SCALARS
  // The signed distance of p (from a box's middle) from that box, hs its half sides, its corners r (at most the shorter
  // half) s smooth: |x|^n + |y|^n = R^n about each corner's centre, n from 2 to 2^1.5 and R from r to 1.25 r as s goes
  // from 0 to 1. 0 on the curve; off it, the curve's value over how fast it grows there (along its normal, to first
  // order). At s = 0 a round corner's, as before. Only within band of the curve is it worked out (two powers a pixel):
  // the curve lies between the circle of R and that of R 2^(1/2 - 1/n) (under 1.107 R), and further than band inside
  // the one or outside the other the round distance has its sign and is as far, which is all a cover, an edge band
  // wide or a shadow that blurred says of it. (mb_sd_corner below: this and a capsule's end easing into its edges.)
  float mb_corner_shape(float2 p, float2 hs, float r, float s, float band) {
    float R = min(r * (1.0 + 0.25 * s), min(hs.x, hs.y));
    float2 q = abs(p) - hs + R;
    float2 m = max(q, 0.0);
    float l = length(m);
    if (s <= 0.0 || min(m.x, m.y) <= 0.0 || l <= R - band || l >= 1.107 * R + band) return l + min(max(q.x, q.y), 0.0) - R;
    float hi = max(m.x, m.y);
    float t = min(m.x, m.y) / hi;
    if (s >= 1.0) {
      // wholly smooth (nearly every corner): the two factors below as polynomials in t, no power (smooth.pion
      // smooth_a, smooth_b: within 2e-5 of them, a hundredth of a pixel over a radius of 200)
      float A = 1.0000098 + t * (-0.00106380035 + t * (0.0390446602 + t * (1.21491043 + t * (-1.49650831 + t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
      float B = 1.00001404 + t * (-0.00136262193 + t * (0.039570688 + t * (0.648050719 + t * (-0.725922772 + t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
      return hi * A - R * B;
    }
    float n = 2.0 + 0.8284271247461903 * s;
    float tn1 = pow(t, n - 1.0);
    float tn = tn1 * t;
    float u = pow(1.0 + tn, 1.0 / n);
    return (hi * u - R) * (1.0 + tn) / (u * sqrt(1.0 + tn1 * tn1));
  }
  // How much further out than the round corner's (rr) a point is once the corner eases into one of its box's edges:
  // along the point's coordinate that way and ha that half side, across and hc the other's (from the box's middle,
  // positive); as far as the corner has no room across, moved along the round corner's normal
  // (smooth.pion capsule_tail).
  float mb_capsule_tail(float along, float across, float ha, float hc, float rr) {
    float k = mb_capsule_room(ha, rr);
    float tight = 1.0 - mb_smoothness(rr, hc);
    if (k <= 0.0 || tight <= 0.0) return 0.0;
    float e = mb_capsule_ease((ha - along) / rr, k);
    if (e == 0.0) return 0.0;
    float qa = along - ha + rr;
    float qc = across - hc + rr;
    float ma = max(qa, 0.0);
    float mc = max(qc, 0.0);
    float l = sqrt(ma * ma + mc * mc);
    float n = l > 0.0 ? mc / l : (qc >= qa ? 1.0 : 0.0);
    return tight * e * rr * n;
  }
  // The signed distance of p (from a box's middle) from that box (mb_corner_shape's), a capsule's end easing into its
  // long edges.
  float mb_sd_corner(float2 p, float2 hs, float r, float s, float band) {
    if (s < 0.0) return mb_corner_shape(p, hs, r, 0.0, band);
    float d = mb_corner_shape(p, hs, r, s, band);
    float rr = min(r * (1.0 + 0.25 * s), min(hs.x, hs.y));
    if (s >= 1.0 || rr <= 0.0) return d;
    float2 a = abs(p);
    return d + (1.0 - s) * (mb_capsule_tail(a.x, a.y, hs.x, hs.y, rr) + mb_capsule_tail(a.y, a.x, hs.y, hs.x, rr));
  }
  // Which of a box's corners' radii r (top left, top right, bottom right, bottom left: scene.pion 36-39) p (from its
  // middle) is drawn by: the one of its quarter's corner.
  float mb_corner_of(float2 p, float4 r) {
    return p.x < 0.0 ? (p.y < 0.0 ? r.x : r.w) : (p.y < 0.0 ? r.y : r.z);
  }
  // The signed distance of p from a clip (scene.pion 16-19 and 24-31, or its outer's 40-51): c its rect (x0 y0 x1 y1), r
  // its corners (top left, then clockwise; 0 square), s how smooth each is. A corner is the curve of the box whose corner
  // it is, where that box has it (its radius as that box drew it): drawn there whatever the clip's own size, so a band a
  // few points high sharing a frame's corner is cut by the frame's very curve, not by one flattened to its half height.
  // Each corner against its own corner point; the rect's edges straight.
  float mb_clip_corner(float2 p, float2 k, float2 inward, float2 hs, float r, float s, float band) {
    float R = r * (1.0 + 0.25 * max(s, 0.0));
    float2 hv = max(hs, float2(R, R));
    return mb_sd_corner(max(hv - (p - k) * inward, float2(0.0, 0.0)), hv, r, s, band);
  }
  float mb_sd_clip(float2 p, float4 c, float4 r, float4 s, float band) {
    float2 hs = max((c.zw - c.xy) * 0.5, float2(0.0, 0.0));
    float2 q = abs(p - (c.xy + hs)) - hs;
    float d = length(max(q, float2(0.0, 0.0))) + min(max(q.x, q.y), 0.0);
    float2 tl = p - c.xy;
    float2 br = c.zw - p;
    if (r.x > 0.0) {
      float lx = r.x * (s.x < 0.0 ? 1.0 : (s.x >= 1.0 ? 1.25 : 1.75));
      if (tl.x < lx && tl.y < lx) d = max(d, mb_clip_corner(p, c.xy, float2(1.0, 1.0), hs, r.x, s.x, band));
    }
    if (r.y > 0.0) {
      float ly = r.y * (s.y < 0.0 ? 1.0 : (s.y >= 1.0 ? 1.25 : 1.75));
      if (br.x < ly && tl.y < ly) d = max(d, mb_clip_corner(p, c.zy, float2(-1.0, 1.0), hs, r.y, s.y, band));
    }
    if (r.z > 0.0) {
      float lz = r.z * (s.z < 0.0 ? 1.0 : (s.z >= 1.0 ? 1.25 : 1.75));
      if (br.x < lz && br.y < lz) d = max(d, mb_clip_corner(p, c.zw, float2(-1.0, -1.0), hs, r.z, s.z, band));
    }
    if (r.w > 0.0) {
      float lw = r.w * (s.w < 0.0 ? 1.0 : (s.w >= 1.0 ? 1.25 : 1.75));
      if (tl.x < lw && br.y < lw) d = max(d, mb_clip_corner(p, c.xw, float2(1.0, -1.0), hs, r.w, s.w, band));
    }
    return d;
  }
  // A box's own corners: r at most its shorter half, as smooth as its size has room for (band: mb_sd_corner's).
  // Negative r encodes a circular-arc corner of radius -r (View::circular_corners).
  float mb_sd_box(float2 p, float2 hs, float r, float band) {
    float room = min(hs.x, hs.y);
    if (r < 0.0) return mb_sd_corner(p, hs, min(-r, room), -1.0, band);
    float rr = min(r, room);
    return mb_sd_corner(p, hs, rr, mb_smoothness(rr, room), band);
  }
  #if defined(ONE_KIND) && (ONE_KIND < 0 || ONE_KIND == 2)
  // A shadow as Core Animation draws one (CALayer shadowRadius: a Gaussian blur of the shape, sigma its radius): the box
  // of half sides hs about p, its corners r, blurred by sigma; how much of it covers p, 0 … 1. The blur across worked
  // out whole (erf); along, four samples of the Gaussian over where it is not nothing (Evan Wallace's rounded box shadow).
  float mb_erf(float x) {
    float s = sign(x);
    float a = abs(x);
    float t = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
    t = t * t;
    return s - s / (t * t);
  }
  float mb_shadow_row(float x, float y, float sigma, float r, float2 hs) {
    float delta = min(hs.y - r - abs(y), 0.0);
    float curved = hs.x - r + sqrt(max(0.0, r * r - delta * delta));
    float k = 0.7071067811865476 / sigma;
    return 0.5 * (mb_erf((x + curved) * k) - mb_erf((x - curved) * k));
  }
  float mb_shadow(float2 p, float2 hs, float r, float sigma) {
    float rr = min(abs(r), min(hs.x, hs.y));
    float lo = clamp(-3.0 * sigma, p.y - hs.y, p.y + hs.y);
    float hi = clamp(3.0 * sigma, p.y - hs.y, p.y + hs.y);
    float st = (hi - lo) / 4.0;
    float y = lo + st * 0.5;
    float v = 0.0;
    for (int i = 0; i < 4; i++) {
      float g = exp(-(y * y) / (2.0 * sigma * sigma)) / (2.5066282746310002 * sigma);
      v += mb_shadow_row(p.x, p.y - y, sigma, rr, hs) * g * st;
      y += st;
    }
    return v;
  }
  #endif
  #if defined(ONE_KIND) && (ONE_KIND < 0 || ONE_KIND == 18)
  // A convex quad or triangle (kind 18, packages/ui/src/shape.pion): vertices v0..v3 in clockwise order (Y-down),
  // local to the instance's rect; mask bits 0..3 enable analytic AA on exterior edges while interior shared
  // triangulation diagonals clip hard (d <= 0) with zero seam. On the interior side (d <= 0) analytic AA uses
  // distance to the edge segment [a, b] so an obtuse sliver triangle's exterior edge cannot fade pixels past its
  // endpoints, while the exterior side (d > 0) keeps perpendicular line distance so adjacent obtuse exterior edges
  // do not clip each other's outer AA fringe.
  float mb_quad_edge(float2 lp, float2 a, float2 b, int aa, float scale) {
    float2 e = b - a;
    float len = length(e);
    if (len < 1e-6) return 1.0;
    float2 p = lp - a;
    float d = dot(p, float2(e.y, -e.x)) / len;
    if (aa == 0) return d <= 0.0 ? 1.0 : 0.0;
    if (d <= 0.0) {
      float s = dot(p, e) / len;
      float dist = s < 0.0 ? length(p) : (s > len ? length(lp - b) : -d);
      return clamp(0.5 + dist * scale, 0.0, 1.0);
    }
    return clamp(0.5 - d * scale, 0.0, 1.0);
  }
  float mb_quad_cover(float2 lp, float2 v0, float2 v1, float2 v2, float2 v3, int mask, float scale) {
    float c = mb_quad_edge(lp, v0, v1, mask & 1, scale);
    c = min(c, mb_quad_edge(lp, v1, v2, mask & 2, scale));
    c = min(c, mb_quad_edge(lp, v2, v3, mask & 4, scale));
    c = min(c, mb_quad_edge(lp, v3, v0, mask & 8, scale));
    return c;
  }
  #endif
  #if defined(ONE_KIND) && (ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 1 || ONE_KIND == 2 || ONE_KIND == 4 || ONE_KIND == 5 || ONE_KIND == 6 || ONE_KIND == 11 || ONE_KIND == 13 || ONE_KIND == 16 || ONE_KIND == 20 || ONE_KIND == 21)
  // How far to move a smooth ground (glass's frost) at the pixel px (in pixels) before it is written to 8 bits a
  // channel, in steps of 1/255: Skia's ordered dither (GrDitherEffect, an 8x8 Bayer matrix by the pixel's place), never
  // half a step either way. Without it a slope of a few steps across a wide frost is written as flat bands, an edge where
  // each step is (contour lines); with it each pixel is the step above or below as often as the slope is near it, and
  // a value already on a step stays it.
  float mb_dither(float2 px) {
    int x = int(floor(px.x)) & 7;
    int y = (int(floor(px.y)) & 7) ^ x;
    int m = ((y & 1) << 5) | ((x & 1) << 4) | ((y & 2) << 2) | ((x & 2) << 1) | ((y & 4) >> 1) | ((x & 4) >> 2);
    return float(m) / 64.0 - 63.0 / 128.0;
  }
  #endif
  #endif
  // corner.sl end
  `;
  const CONTAINED_GLSL = `
  // A contained blur extends the picture at its actual curved boundary, rather than cropping all four straight edges
  // to a corner's inset. Points already in the picture stay where they are. Near a curve, keep a little inside its
  // antialiased edge so the bilinear sample itself cannot bring in the background outside the clip.
  #ifndef MB_CONTAINED_LOOP
  #define MB_CONTAINED_LOOP
  #endif
  float mb_max4(float4 v) { return max(max(v.x, v.y), max(v.z, v.w)); }
  float mb_contained_rect_dist(float2 p, float4 c) {
    float2 hs = (c.zw - c.xy) * 0.5;
    float2 q = abs(p - c.xy - hs) - hs;
    return length(max(q, float2(0.0, 0.0))) + min(max(q.x, q.y), 0.0);
  }
  // The same clip as mb_sd_clip, traversed so a runtime shader compiler need only compile one corner's calculation.
  float mb_contained_clip_dist(float2 p, float4 c, float4 r, float4 s) {
    float2 hs = max((c.zw - c.xy) * 0.5, float2(0.0, 0.0));
    float2 q = abs(p - (c.xy + hs)) - hs;
    float d = length(max(q, float2(0.0, 0.0))) + min(max(q.x, q.y), 0.0);
    MB_CONTAINED_LOOP for (int i = 0; i < 4; i++) {
      if (r[i] > 0.0) {
        float2 inward = float2(i == 0 || i == 3 ? 1.0 : -1.0, i < 2 ? 1.0 : -1.0);
        float2 corner = float2(inward.x > 0.0 ? c.x : c.z, inward.y > 0.0 ? c.y : c.w);
        d = max(d, mb_clip_corner(p, corner, inward, hs, r[i], s[i], 1e9));
      }
    }
    return d;
  }
  float mb_contained_dist(float2 p, float4 box, float4 rr, float4 clip, float4 rc, float4 rs,
                          float4 outer, float4 orc, float4 ors) {
    float2 hs = (box.zw - box.xy) * 0.5;
    float2 q = p - box.xy - hs;
    float d = max(mb_sd_box(q, hs, mb_corner_of(q, rr), 1e9), mb_contained_clip_dist(p, clip, rc, rs));
    if (mb_max4(orc) > 0.0) d = max(d, mb_contained_clip_dist(p, outer, orc, ors));
    return d;
  }
  // Skip the distance and search entirely along the straight parts of the edges and in the middle of the picture.
  bool mb_contained_corner(float2 p, float4 c, float4 r, float pad) {
    // A capsule's easing can reach two radii along its long edge.
    float4 ar = abs(r);
    float4 R = ar * 2.5 + float4(pad, pad, pad, pad);
    return (ar.x > 0.0 && p.x < c.x + R.x && p.y < c.y + R.x) ||
           (ar.y > 0.0 && p.x > c.z - R.y && p.y < c.y + R.y) ||
           (ar.z > 0.0 && p.x > c.z - R.z && p.y > c.w - R.z) ||
           (ar.w > 0.0 && p.x < c.x + R.w && p.y > c.w - R.w);
  }
  float2 mb_contained_point(float2 p, float4 box, float4 rr, float4 clip, float4 rc, float4 rs,
                            float4 outer, float4 orc, float4 ors, float pixel) {
    float pad = 1.5 * pixel;
    if (!mb_contained_corner(p, box, rr, pad) && !mb_contained_corner(p, clip, rc, pad) &&
        !mb_contained_corner(p, outer, orc, pad)) return p;
    float2 lo = max(box.xy, clip.xy), hi = min(box.zw, clip.zw);
    if (mb_max4(orc) > 0.0) { lo = max(lo, outer.xy); hi = min(hi, outer.zw); }
    float2 inside = (lo + hi) * 0.5;
    float2 outside = p;
    float id = 0.0, inset = 0.0;
    // One distance evaluation in the shader: check p, find an interior point, then bisect towards the edge twelve times.
    // A clip can leave only a corner of the box visible, so try each shape's centre clamped to the intersection too.
    MB_CONTAINED_LOOP for (int i = 0; i < 17; i++) {
      float2 probe = p;
      if (i == 1) probe = (lo + hi) * 0.5;
      else if (i == 2) probe = clamp((clip.xy + clip.zw) * 0.5, lo, hi);
      else if (i == 3) probe = clamp((box.xy + box.zw) * 0.5, lo, hi);
      else if (i == 4) probe = mb_max4(orc) > 0.0 ? clamp((outer.xy + outer.zw) * 0.5, lo, hi) : inside;
      else if (i > 4) probe = (outside + inside) * 0.5;
      float d = mb_contained_dist(probe, box, rr, clip, rc, rs, outer, orc, ors);
      if (i == 0) {
        if (d <= -pad) return p;
        // Near a straight edge, the original pixel is already picture even in the antialiasing band.
        float straight = max(mb_contained_rect_dist(p, box), mb_contained_rect_dist(p, clip));
        if (mb_max4(orc) > 0.0) straight = max(straight, mb_contained_rect_dist(p, outer));
        if (d <= straight + 0.001 * pixel) return p;
      } else if (i <= 4) {
        if (i == 1 || d < id) { inside = probe; id = d; }
        if (i == 4) {
          if (id >= 0.0) return p;
          inset = min(pad, -id * 0.5);
        }
      } else if (d > -inset) outside = probe;
      else inside = probe;
    }
    return inside;
  }
  `;
  // What the fragment shader and the bare words' state pass (VEIL_FS) both work out of what is behind bare adaptive
  // words: needs backdrop() and luma() defined before it (gles_render.h MB_BARE_INK_GLSL)
  const BARE_INK_GLSL = `
  float mb_srgb_to_lin(float c) {
    return c <= 0.04045 ? (c / 12.92) : pow(max((c + 0.055) / 1.055, 0.0), 2.4);
  }
  float mb_wcag_luma(vec3 c) {
    return 0.2126 * mb_srgb_to_lin(c.r) + 0.7152 * mb_srgb_to_lin(c.g) + 0.0722 * mb_srgb_to_lin(c.b);
  }
  // (the trimmed mean of what is behind box c ± h, and the least and most of it, each but the one most apart)
  vec3 mb_backdrop_wcag_range(vec2 c, vec2 h) {
    float sum = 0.0;
    float mx1 = -1.0, mx2 = -1.0;
    float mn1 = 2.0, mn2 = 2.0;
    for (int iy = -1; iy <= 1; iy++) {
      float py = c.y + float(iy) * (h.y * 0.60);
      for (int ix = -2; ix <= 2; ix++) {
        float px = c.x + float(ix) * (h.x * 0.38);
        float y = mb_wcag_luma(backdrop(vec2(px, py)));
        sum += y;
        if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }
        if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }
      }
    }
    return vec3((sum - mx1 - mx2 - mn1 - mn2) / 11.0, mn2, mx2);
  }
  float mb_backdrop_wcag_luma_rect(vec2 c, vec2 h) {
    return mb_backdrop_wcag_range(c, h).x;
  }
  float mb_lin_to_srgb(float y) {
    y = clamp(y, 0.0, 1.0);
    return y <= 0.0031308 ? (12.92 * y) : (1.055 * pow(max(y, 0.0), 1.0 / 2.4) - 0.055);
  }
  vec2 mb_bare_half(float v) {
    float w = floor(v / 4096.0);
    return vec2(w, v - w * 4096.0);
  }
  vec3 mb_bare_ink_for(vec3 rgb, float Lbg) {
    float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);
    if (ch > 0.08) return rgb;
    float origL = luma(rgb);
    float origY = mb_wcag_luma(rgb);
    float target = 4.65;
    float out_c;
    if (Lbg >= 0.1792) {
      float pref = origL < 0.5 ? origL : clamp(1.0 - origL, 0.02, 0.45);
      float y_pref = origL < 0.5 ? origY : mb_srgb_to_lin(pref);
      float y_max = max(0.0, (Lbg + 0.05) / target - 0.05);
      if (origL < 0.5 && origY <= y_max) return rgb;
      out_c = mb_lin_to_srgb(min(y_pref, y_max));
    } else {
      float pref = origL >= 0.5 ? origL : clamp(1.06 - origL, 0.55, 0.98);
      float y_pref = origL >= 0.5 ? origY : mb_srgb_to_lin(pref);
      float y_min = min(1.0, target * (Lbg + 0.05) - 0.05);
      if (origL >= 0.5 && origY >= y_min) return rgb;
      out_c = mb_lin_to_srgb(max(y_pref, y_min));
    }
    return vec3(out_c);
  }
  // (the ink bare words of ink rgb take over r, what is behind them: one ink by the trimmed mean r.x)
  vec3 mb_bare_ink_pick(vec3 rgb, vec3 r) {
    return mb_bare_ink_for(rgb, r.x);
  }
`;
  // Adaptive-ink vertex shader for kinds that resolve adaptive / bare ink (0, 7, 10, 11, -1): computes ink once on the
  // two provoking vertices (vid == 2 || vid == 5 in WebGL2 / GLES3) instead of per-fragment.
  const VS_AD_DECLS = `
  uniform highp sampler2D u_bd;
  uniform vec4 u_map;
  uniform vec4 u_uvc;
  uniform float u_through;
  uniform highp sampler2D u_ad;
  uniform vec4 u_ad_box[16];
  uniform int u_ad_n;
  uniform int u_ad_cur;
  uniform highp sampler2D u_veil;
  vec4 backdrop4(vec2 p) {
    return textureLod(u_bd, clamp(p * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw), 0.0);
  }
  vec3 backdrop(vec2 p) {
    return backdrop4(p).rgb;
  }
  float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
  float mb_ink_luma(vec3 c) { return dot(c * c, vec3(0.2126, 0.7152, 0.0722)); }
  float mb_backdrop_luma_rect(vec2 c, vec2 h, float hole_y) {
    float sum = 0.0;
    float mx1 = -1.0, mx2 = -1.0;
    float mn1 = 2.0, mn2 = 2.0;
    for (int iy = -1; iy <= 1; iy++) {
      float py = c.y + float(iy) * (h.y * 0.60);
      for (int ix = -2; ix <= 2; ix++) {
        float px = c.x + float(ix) * (h.x * 0.38);
        vec4 smp = backdrop4(vec2(px, py));
        float a = (u_through > 0.5) ? clamp(smp.a, 0.0, 1.0) : 1.0;
        float y = mb_ink_luma(clamp(smp.rgb + vec3((1.0 - a) * hole_y), 0.0, 1.0));
        sum += y;
        if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }
        if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }
      }
    }
    return (sum - mx1 - mx2 - mn1 - mn2) / 11.0;
  }
  float mb_unpack16(vec2 rg) {
    float hi = floor(clamp(rg.x, 0.0, 1.0) * 255.0 + 0.5);
    float lo = floor(clamp(rg.y, 0.0, 1.0) * 255.0 + 0.5);
    return (hi * 256.0 + lo) / 65535.0;
  }
  vec4 ad_sample_ink(vec2 ac, vec2 self_c, float fallback_r, bool prefer_dark) {
    if (u_ad_n > 0) {
      int best = -1, best_score = -1;
      float best_d = 1e9;
      vec4 best_px = vec4(0.0);
      for (int i = 0; i < 16; i++) {
        if (i >= u_ad_n) break;
        vec4 box = u_ad_box[i];
        float d = length(ac - box.xy);
        if (d <= 2.0) {
          vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);
          int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
          bool slot_dark = (code >= 48 && code <= 95);
          bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);
          bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);
          bool in_cur = ((u_ad_cur & (1 << i)) != 0);
          int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);
          if (score > best_score || (score == best_score && d < best_d)) {
            best = i; best_score = score; best_d = d; best_px = px;
          }
        }
      }
      if (best < 0) {
        best_score = -1;
        best_d = 1e9;
        for (int i = 0; i < 16; i++) {
          if (i >= u_ad_n) break;
          vec4 box = u_ad_box[i];
          vec2 diff = abs(ac - box.xy);
          if (diff.x <= box.z + 2.0 && diff.y <= box.w + 2.0) {
            float d = length(diff);
            vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);
            int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
            bool slot_dark = (code >= 48 && code <= 95);
            bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);
            bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);
            bool in_cur = ((u_ad_cur & (1 << i)) != 0);
            int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);
            if (score > best_score || (score == best_score && d < best_d)) {
              best = i; best_score = score; best_d = d; best_px = px;
            }
          }
        }
      }
      if (best >= 0) {
        return vec4(mb_unpack16(best_px.rg), best_px.a, best_px.b, 1.0);
      }
    }
    float bgL = mb_backdrop_luma_rect(ac, vec2(max(fallback_r, 1.0)), prefer_dark ? 0.0 : 1.0);
    float fbLatch = prefer_dark ? (64.0 / 255.0) : 0.0;
    return vec4(1.0 - smoothstep(0.06, 0.34, bgL), bgL, fbLatch, 0.0);
  }
  vec3 mb_adaptive_ink_at(vec3 rgb, vec2 ac, float fallback_r, vec4 rect) {
    float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);
    float origL = luma(rgb);
    if (ch > 0.08) return rgb;
    vec4 cap = ad_sample_ink(ac, rect.xy + rect.zw * 0.5, fallback_r, origL >= 0.5);
    float capsuleDarkT = cap.x;
    float capsuleBgL = cap.y;
    float capsuleLatch = cap.z;
    if (origL >= 0.5) {
      if (cap.w < 0.5) return rgb;
      int code = int(floor(clamp(capsuleLatch, 0.0, 1.0) * 255.0 + 0.5));
      if (code < 48 || code > 95) return rgb;
      float liftW = smoothstep(0.03, 0.08, capsuleBgL);
      return mix(rgb, max(rgb, vec3(0.95)), liftW);
    }
    int code = int(floor(clamp(capsuleLatch, 0.0, 1.0) * 255.0 + 0.5));
    if (code >= 160) {
      float inkT = smoothstep(0.0, 1.0, capsuleDarkT);
      float lightL = clamp(1.06 - origL, 0.68, 0.98);
      return mix(rgb, vec3(lightL), inkT);
    }
    if (origL > 0.16) {
      float darkT = smoothstep(0.0, 1.0, capsuleDarkT);
      return mix(rgb, min(rgb, vec3(0.20)), darkT);
    }
    return rgb;
  }
  ${BARE_INK_GLSL}
  vec3 mb_bare_adaptive_ink_at(vec3 rgb, vec2 ac, vec2 h) {
    return mb_bare_ink_pick(rgb, mb_backdrop_wcag_range(ac, max(h, vec2(1.0))));
  }
  // (bare words' ink, their box ac ± h: between their ink on the light side of grey and on the dark side as their state
  // says (st.g, eased over time: VEIL_FS), or picked now where they have none)
  vec3 mb_bare_ink_held(vec3 rgb, vec2 ac, vec2 h, vec4 st) {
    if (st.a < 0.5) return mb_bare_adaptive_ink_at(rgb, ac, h);
    float bg = mb_backdrop_wcag_luma_rect(ac, max(h, vec2(1.0)));
    return mix(mb_bare_ink_for(rgb, min(bg, 0.1791)), mb_bare_ink_for(rgb, max(bg, 0.1792)), st.g);
  }
  // (the state of bare words whose slot the host put in p.z, as -(slot + 1); none: a = 0)
  vec4 mb_bare_state(float pz) {
    return pz < 0.0 ? texelFetch(u_veil, ivec2(int(-pz + 0.5) - 1, 0), 0) : vec4(0.0);
  }
  vec2 ad_sample(vec2 ac, float fallback_r, bool is_dark_glass, float tint_a) {
    if (u_ad_n > 0) {
      int best = -1;
      float best_d = 1e9;
      vec4 best_px = vec4(0.0);
      for (int i = 0; i < 16; i++) {
        if (i >= u_ad_n) break;
        float d = length(ac - u_ad_box[i].xy);
        if (d <= 2.0 && d < best_d) {
          vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);
          int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
          bool slot_dark = (code >= 48 && code <= 95);
          if (slot_dark != is_dark_glass) continue;
          best = i; best_d = d; best_px = px;
        }
      }
      if (best < 0) {
        best_d = 1e9;
        for (int i = 0; i < 16; i++) {
          if (i >= u_ad_n) break;
          vec2 diff = abs(ac - u_ad_box[i].xy);
          if (diff.x <= u_ad_box[i].z + 2.0 && diff.y <= u_ad_box[i].w + 2.0) {
            float d = length(diff);
            if (d < best_d) {
              vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);
              int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
              bool slot_dark = (code >= 48 && code <= 95);
              if (slot_dark != is_dark_glass) continue;
              best = i; best_d = d; best_px = px;
            }
          }
        }
      }
      if (best >= 0) {
        return vec2(mb_unpack16(best_px.rg), 1.0);
      }
    }
    float bgL = mb_backdrop_luma_rect(ac, vec2(max(fallback_r, 1.0)), is_dark_glass ? 0.0 : 1.0);
    float baseDens = mix(0.404, tint_a, smoothstep(0.405, 0.46, tint_a));
    float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
    if (is_dark_glass) return vec2(smoothstep(0.08, 0.42, bgL) * (1.0 - extra), 0.0);
    float c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));
    float effBgL = c_eq * c_eq;
    return vec2((1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra), 0.0);
  }`;
  const VS_AD_BODY = `
    if (vid == 2 || vid == 5) {
      if (kind == 7) {
        // inked by how light what is under its glass is, looked at round the glass's middle and locally
        // (bare, slot 23 below 0: one ink for the whole text, from its own box, held over time as its state says)
        v_color.rgb = a_pad.w < 0.0 ? mb_bare_ink_held(a_color.rgb, a_pad.yz, mb_bare_half(-a_pad.w), mb_bare_state(a_p.z))
                                    : mb_adaptive_ink_at(a_color.rgb, a_pad.yz, a_pad.w * 0.5, a_rect);
      } else if (kind == 10 || kind == 11 || kind == 18) {
        // (bare: inked by what is behind the line's or the shape's own middle (a shape's offset in p.zw), one ink for all of it)
        if (a_pad.w > 0.0) v_color.rgb = mb_adaptive_ink_at(a_color.rgb, a_pad.yz, a_pad.w * 0.5, a_rect);
        else if (a_pad.w < 0.0)
          v_color.rgb = mb_bare_adaptive_ink_at(a_color.rgb, a_rect.xy + a_rect.zw * 0.5 + ((kind == 11 || kind == 18) ? a_p.zw : vec2(0.0)),
                                                vec2(max(-a_pad.w * 0.5, 1.0)));
      } else if (kind == 0 && a_pad.w < 0.0 && !tail_05) {
        vec4 col = a_color;
        float ch = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);
        vec4 cap = ad_sample_ink(a_pad.yz, a_rect.xy + a_rect.zw * 0.5, -a_pad.w * 0.5, false);
        int code = int(floor(clamp(cap.z, 0.0, 1.0) * 255.0 + 0.5));
        float darkT = (code >= 160) ? cap.x : 0.0;
        if (ch <= 0.08 && luma(col.rgb) < 0.5) {
          col.rgb = mix(col.rgb, vec3(1.0), darkT);
          col.a = mix(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.28), darkT);
        } else if (ch > 0.08 && luma(col.rgb) < 0.35) {
          col.rgb = mix(col.rgb, min(col.rgb * 1.65 + vec3(0.28, 0.20, 0.18), vec3(1.0)), darkT);
          col.a = mix(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.36), darkT);
        }
        v_color = col;
      } else if (kind == 6 && a_c2.z < -0.5) {
        if (smoothstep(0.105, 0.305, a_color.a) > 0.0) {
          bool is_dark_v = (luma(a_color.rgb) < 0.35);
          bool merged_v = (a_pad.w > 0.0);
          vec2 ac = merged_v ? ((u_gb.xy + u_gb.zw) * 0.5) : (a_rect.xy + a_rect.zw * 0.5);
          float ar = (merged_v ? max(min(u_gb.z - u_gb.x, u_gb.w - u_gb.y) * 0.5, 1.0) : max(min(a_rect.z, a_rect.w) * 0.5, 1.0)) * 0.5;
          vec2 ad = ad_sample(ac, ar, is_dark_v, a_color.a);
          v_pad.x = ad.x;
          v_p.y = 6.0 + ad.y * 0.25;
        }
      }
    }`;
  const VS_AD = `#version 300 es
${makeVSBody(VS_AD_DECLS, VS_AD_BODY)}`;
  // null selects the shared base VS. The single-liquid programs still draw physical kind 6.
  // The all-kinds program (-1) reads the kind per instance, including quads (18).
  function vertexKind(kind) {
    if (kind === MB_KIND_LIQUID_SINGLE || kind === MB_KIND_LIQUID_REG) return 6;
    return kind === -1 || kind === 0 || kind === 6 || kind === 7 || kind === 10 || kind === 11 || kind === 18 ? kind : null;
  }

  function vertexSource(key) {
    if (key === null) return VS;
    if (key === -1) return VS_AD;
    const header = '#version 300 es\n';
    return header + '#define MB_VERTEX_KIND ' + key + '\n' + VS_AD.slice(header.length);
  }

  // Only the inner radii can vary in the round variant. The other variants use rectangular coverage.
  function roundClipKind(kind) {
    return kind === 0 || kind === 7 || kind === 11;
  }

  // Software renderers pay for each inlined distance call at first draw. Keep the unrolled paths on hardware.
  function fragmentSource(kind, short, compact = false) {
    const header = '#version 300 es\n';
    const clip = !short ? '' : roundClipKind(kind) ? '#define MB_ROUND_CLIP 1\n' : '#define MB_PLAIN_CLIP 1\n';
    const mode = compact ? '#define MB_COMPACT 1\n' : '';
    return header + '#define ONE_KIND ' + kind + '\n' + clip + mode + FS.slice(header.length);
  }

  const FS = `#version 300 es
  precision highp float;
  precision highp int;
  #ifndef ONE_KIND
  #define ONE_KIND -1
  #endif
  // Liquid glass compile-time specialization:
  //   ONE_KIND 6  : merged liquid group (sd_group, no single shape, no droplet, no bubble tail)
  //   ONE_KIND 20 : regular single liquid glass (col.a > 0.106, no bubble tail, no droplet, no clear branch)
  //   ONE_KIND 21 : clear / droplet single liquid glass (col.a <= 0.104, no bubble tail, no regular glass branches)
  //   ONE_KIND 13 : full single liquid glass (bubble-tail liquid glass & full single-shape parity)
  #if ONE_KIND < 0 || ONE_KIND == 6 || ONE_KIND == 13 || ONE_KIND == 20 || ONE_KIND == 21
  #define MB_HAS_LIQUID 1
  #else
  #define MB_HAS_LIQUID 0
  #endif
  #if ONE_KIND == 13 || ONE_KIND == 20 || ONE_KIND == 21
  #define MB_SINGLE_LIQUID 1
  #else
  #define MB_SINGLE_LIQUID 0
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 13 || ONE_KIND == 21
  #define MB_HAS_DROPLET 1
  #else
  #define MB_HAS_DROPLET 0
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 5 || ONE_KIND == 13
  #define MB_HAS_BUBBLE 1
  #else
  #define MB_HAS_BUBBLE 0
  #endif
  #if ONE_KIND != 21
  #define MB_HAS_REG_LIQUID 1
  #else
  #define MB_HAS_REG_LIQUID 0
  #endif
  #if ONE_KIND != 20
  #define MB_HAS_CLEAR_LIQUID 1
  #else
  #define MB_HAS_CLEAR_LIQUID 0
  #endif
  flat in vec4 v_rot;
  flat in vec4 v_rect; flat in vec4 v_packed; flat in vec4 v_color; flat in vec4 v_c2; flat in vec4 v_clip; flat in vec4 v_pad;
  flat in vec4 v_rc; flat in vec4 v_rr; flat in vec4 v_oclip; flat in vec4 v_orc;
  flat in uvec4 v_rs_ors;
  flat in vec4 v_rclip;
  in vec4 v_ramp;
  vec4 v_p;
  // (v_rs_ors taken apart: main)
  vec4 v_rs;
  vec4 v_ors;
  uniform float u_scale;
  uniform float u_top;
  uniform bool u_blur_layer;
  uniform float u_gamut;
  uniform vec2 u_origin;
  // the glyphs' atlas: an array of pages ${ATLAS} square (a glyph on page p is p pages down: H.atlasPages)
  uniform highp sampler2DArray u_atlas;
  uniform sampler2D u_img;
  uniform int u_img_mips;
  // glass (packages/ui/src/glass.pion): the blurred copy under it and where a point is in it (uv = p * u_map.xy + u_map.zw, kept
  // in u_uvc), a liquid group's shapes and corners, how many
  uniform highp sampler2D u_bd;
  uniform vec4 u_map;
  uniform vec4 u_uvc;
  // a liquid group's bounds (as the vertex shader has them)
  uniform vec4 u_gb;
  uniform vec4 u_shape[8];
  uniform vec4 u_rad[8];
  uniform int u_n;
  uniform float u_through;
  uniform vec2 u_glight;
  uniform highp sampler2D u_ad;
  uniform vec4 u_ad_box[16];
  uniform int u_ad_n;
  out vec4 o;
  vec3 mb_luma_weights(float gf) { return (int(gf + 0.5) & 1) != 0 ? vec3(0.2289746, 0.6917385, 0.0792869) : vec3(0.2126, 0.7152, 0.0722); }
  float mb_srgb_to_lin_1(float v) { return v <= 0.04045 ? v / 12.92 : pow(max((v + 0.055) / 1.055, 0.0), 2.4); }
  float mb_lin_to_srgb_1(float v) { float x = clamp(v, 0.0, 1.0); return x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1.0 / 2.4) - 0.055; }
  vec3 mb_srgb_to_p3(vec3 c) {
    vec3 l = vec3(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
    vec3 p = vec3(0.8224619687 * l.r + 0.1775380313 * l.g, 0.0331941989 * l.r + 0.9668058011 * l.g, 0.0170826307 * l.r + 0.0723974407 * l.g + 0.9105199286 * l.b);
    return vec3(mb_lin_to_srgb_1(p.r), mb_lin_to_srgb_1(p.g), mb_lin_to_srgb_1(p.b));
  }
  vec4 mb_srgb_premul_to_p3(vec4 p) {
    if (p.a <= 1e-5) return p;
    vec3 unp = clamp(p.rgb / p.a, 0.0, 1.0);
    return vec4(mb_srgb_to_p3(unp) * p.a, p.a);
  }
  vec3 mb_p3_to_srgb(vec3 c) {
    vec3 l = vec3(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
    vec3 s = vec3(1.2249401763 * l.r - 0.2249401763 * l.g, -0.0420569547 * l.r + 1.0420569547 * l.g, -0.0196375546 * l.r - 0.0786360456 * l.g + 1.0982736002 * l.b);
    return vec3(mb_lin_to_srgb_1(s.r), mb_lin_to_srgb_1(s.g), mb_lin_to_srgb_1(s.b));
  }
  vec4 mb_p3_premul_to_srgb(vec4 p) {
    if (p.a <= 1e-5) return p;
    vec3 unp = clamp(p.rgb / p.a, 0.0, 1.0);
    return vec4(mb_p3_to_srgb(unp) * p.a, p.a);
  }
  vec4 mb_convert_ext_tex(vec4 pic, float gf_f) {
    int gf = int(gf_f + 0.5);
    if ((gf & 2) != 0) return mb_p3_premul_to_srgb(pic);
    if ((gf & 4) != 0) return mb_srgb_premul_to_p3(pic);
    return pic;
  }
  ${CORNERS}
  #if ONE_KIND == 4
  float mb_cr(float x) {
    x = abs(x);
    if (x >= 2.0) return 0.0;
    if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;
    return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
  }
  void mb_cr5(float tc, float inv_sz, float s, out float u[5], out float w[5]) {
    float c = floor(tc), f = tc - c, is = 1.0 / s;
    float k0 = mb_cr((-3.0 - f) * is), k1 = mb_cr((-2.0 - f) * is);
    float k2 = mb_cr((-1.0 - f) * is), k3 = mb_cr(( 0.0 - f) * is);
    float k4 = mb_cr(( 1.0 - f) * is), k5 = mb_cr(( 2.0 - f) * is);
    float k6 = mb_cr(( 3.0 - f) * is), k7 = mb_cr(( 4.0 - f) * is);
    float wA = k0 + k1, wC = k3 + k4, wE = k6 + k7;
    float sum = wA + k2 + wC + k5 + wE;
    float norm = sum > 1e-6 ? 1.0 / sum : 1.0;
    u[0] = (c - 2.5 + (wA < -1e-6 ? k1 / wA : 0.0)) * inv_sz;
    u[1] = (c - 0.5) * inv_sz;
    u[2] = (c + 0.5 + (wC >  1e-6 ? k4 / wC : 0.0)) * inv_sz;
    u[3] = (c + 2.5) * inv_sz;
    u[4] = (c + 3.5 + (wE < -1e-6 ? k7 / wE : 0.0)) * inv_sz;
    w[0] = wA * norm; w[1] = k2 * norm; w[2] = wC * norm; w[3] = k5 * norm; w[4] = wE * norm;
  }
  vec4 mb_sample_pic(vec2 uv, vec2 dudx, vec2 dudy) {
    vec2 sz = vec2(textureSize(u_img, 0));
    vec2 rate = vec2(length(dudx * sz), length(dudy * sz));
    if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005)
      return textureLod(u_img, uv, 0.0);
    if (max(rate.x, rate.y) <= 1.005) {
      vec2 pos = uv * sz - 0.5;
      vec2 tc = floor(pos), f = pos - tc;
      vec2 f2 = f * f, f3 = f2 * f;
      vec2 w0 = -0.5 * f3 + f2 - 0.5 * f;
      vec2 w1 =  1.5 * f3 - 2.5 * f2 + 1.0;
      vec2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
      vec2 w3 =  0.5 * f3 - 0.5 * f2;
      vec2 w12 = w1 + w2;
      vec2 t0 = (tc - 0.5) / sz;
      vec2 t12 = (tc + 0.5 + w2 / w12) / sz;
      vec2 t3 = (tc + 2.5) / sz;
      vec4 c =
        (textureLod(u_img, vec2(t0.x,  t0.y),  0.0) * w0.x  +
         textureLod(u_img, vec2(t12.x, t0.y),  0.0) * w12.x +
         textureLod(u_img, vec2(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +
        (textureLod(u_img, vec2(t0.x,  t12.y), 0.0) * w0.x  +
         textureLod(u_img, vec2(t12.x, t12.y), 0.0) * w12.x +
         textureLod(u_img, vec2(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +
        (textureLod(u_img, vec2(t0.x,  t3.y),  0.0) * w0.x  +
         textureLod(u_img, vec2(t12.x, t3.y),  0.0) * w12.x +
         textureLod(u_img, vec2(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;
      c.a = clamp(c.a, 0.0, 1.0);
      c.rgb = clamp(c.rgb, 0.0, c.a);
      return c;
    }
    float rmin = min(rate.x, rate.y);
    int mips = max(u_img_mips, 1);
    int L = (mips > 1 && rmin > 2.0) ? min(int(max(0.0, ceil(log2(rmin)) - 1.0)), mips - 1) : 0;
    vec2 msz = vec2(textureSize(u_img, L));
    vec2 s = vec2(length(dudx * msz), length(dudy * msz));
    if (max(s.x, s.y) > 2.05) return textureGrad(u_img, uv, dudx, dudy);
    float ux[5], wx[5], uy[5], wy[5];
    mb_cr5(uv.x * msz.x - 0.5, 1.0 / msz.x, max(s.x, 1.0), ux, wx);
    mb_cr5(uv.y * msz.y - 0.5, 1.0 / msz.y, max(s.y, 1.0), uy, wy);
    vec4 c = vec4(0.0);
    float lv = float(L);
    for (int j = 0; j < 5; j++) {
      vec4 row = vec4(0.0);
      for (int i = 0; i < 5; i++)
        row += textureLod(u_img, vec2(ux[i], uy[j]), lv) * wx[i];
      c += row * wy[j];
    }
    c.a = clamp(c.a, 0.0, 1.0);
    c.rgb = clamp(c.rgb, 0.0, c.a);
    return c;
  }
  #elif ONE_KIND < 0
  vec4 mb_sample_pic(vec2 uv, vec2 dudx, vec2 dudy) {
    return textureGrad(u_img, uv, dudx, dudy);
  }
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 5 || ONE_KIND == 8 || MB_HAS_LIQUID
  float sd_rr(vec2 p, vec4 r, vec4 rad) {
    vec2 hs = r.zw * 0.5;
    return mb_sd_box(p - r.xy - hs, hs, mb_corner_of(p - r.xy - hs, rad), 1e9);
  }
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 5
  // a notch cut into the top edge (scene.pion 21-23): a circle about the top's middle (pad.y below it, pad.z its
  // radius), met by the edge through fillets (pad.w): the rounded intersection with what is outside the circle
  float notch_cut(float d, vec2 p, vec4 r, vec4 pad) {
    if (pad.z <= 0.0) return d;
    float b = pad.z - length(p - vec2(r.x + r.z * 0.5, r.y + pad.y));
    float f = max(pad.w, 0.0);
    vec2 u = max(vec2(f + d, f + b), 0.0);
    return min(-f, max(d, b)) + length(u);
  }
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 2 || ONE_KIND == 5 || ONE_KIND == 13
  float sd_popover_arrow(vec2 p, vec4 r, vec4 rad, float pad_w) {
    vec2 hs0 = r.zw * 0.5;
    float d_box = mb_sd_box(p - r.xy - hs0, hs0, mb_corner_of(p - r.xy - hs0, rad), 1e9);
    float code = -pad_w - 3.0;
    int side = int(floor(code / 4096.0));
    float off = (code - float(side) * 4096.0) * 0.5;
    float edge_len = (side < 2) ? r.z : r.w;
    float cross_len = (side < 2) ? r.w : r.z;
    float r_a = (side == 0) ? rad.x : ((side == 1) ? rad.w : ((side == 2) ? rad.x : rad.y));
    float r_b = (side == 0) ? rad.y : ((side == 1) ? rad.z : ((side == 2) ? rad.w : rad.z));
    float min_off = min(edge_len * 0.5, max(abs(r_a), 4.0) + 14.0);
    float max_off = max(edge_len * 0.5, edge_len - max(abs(r_b), 4.0) - 14.0);
    off = clamp(off, min_off, max_off);
    vec2 q;
    if (side == 0) q = vec2(p.x - (r.x + off), p.y - r.y);
    else if (side == 1) q = vec2(p.x - (r.x + off), (r.y + r.w) - p.y);
    else if (side == 2) q = vec2(p.y - (r.y + off), p.x - r.x);
    else q = vec2(p.y - (r.y + off), (r.x + r.z) - p.x);
    float edge_margin = min(off, edge_len - off);
    float base_y = min(min(22.0, cross_len * 0.5), max(2.0, edge_margin - 15.0));
    float apex_y = -7.5;
    float tip_r = 2.5;
    float half_b = base_y - apex_y;
    vec2 u = vec2(abs(q.x), q.y);
    vec2 v = u - vec2(0.0, apex_y);
    vec2 e = vec2(half_b, half_b);
    float t = clamp(dot(v, e) / max(dot(e, e), 1e-6), 0.0, 1.0);
    vec2 w1 = v - e * t;
    vec2 w2 = vec2(max(u.x - half_b, 0.0), u.y - base_y);
    float d2 = min(dot(w1, w1), dot(w2, w2));
    float s_in = max((v.x - v.y) * 0.70710678, u.y - base_y);
    float d_tri = (s_in < 0.0 ? -sqrt(d2) : sqrt(d2)) - tip_r;
    float h_sm = max(4.0 - abs(d_box - d_tri), 0.0) * 0.25;
    return min(d_box, d_tri) - h_sm * h_sm;
  }
  #endif
  #if MB_HAS_BUBBLE
  vec2 mb_cbez_dw(vec2 q, vec2 p0, vec2 p1, vec2 p2, vec2 p3, int n) {
    vec2 a = p0;
    float d2 = 1e20;
    float w = 0.0;
    float inv_n = 1.0 / float(n);
    for (int i = 1; i <= 12; i++) {
      if (i > n) break;
      float t = float(i) * inv_n;
      float m = 1.0 - t;
      float m2 = m * m, t2 = t * t;
      vec2 b = (m2 * m) * p0 + (3.0 * m2 * t) * p1 + (3.0 * m * t2) * p2 + (t2 * t) * p3;
      vec2 pa = q - a, ba = b - a;
      float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-8), 0.0, 1.0);
      vec2 diff = pa - ba * h;
      d2 = min(d2, dot(diff, diff));
      if ((a.y > q.y) != (b.y > q.y)) {
        if (q.x < a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) w = 1.0 - w;
      }
      a = b;
    }
    return vec2(d2, w);
  }
  float sd_bubble_shape(vec2 p, vec4 r, vec4 rad, float pad_w) {
    if (r.z <= 0.0 || r.w <= 0.0) return 1e6;
    if (pad_w > -0.5) {
      vec2 hs0 = r.zw * 0.5;
      return mb_sd_box(p - r.xy - hs0, hs0, mb_corner_of(p - r.xy - hs0, rad), 1e9);
    }
    if (pad_w <= -2.5) {
      return sd_popover_arrow(p, r, rad, pad_w);
    }
    float tail_side = (pad_w > -1.5) ? 1.0 : -1.0;
    float w = r.z, h = r.w;
    vec2 lp = vec2(tail_side > 0.0 ? (p.x - r.x) : (r.x + w - p.x), p.y - r.y);
    float tl = tail_side > 0.0 ? rad.x : rad.y;
    float tr = tail_side > 0.0 ? rad.y : rad.x;
    float bl = tail_side > 0.0 ? rad.w : rad.z;
    vec2 hs = vec2(w * 0.5, h * 0.5);
    vec2 c = lp - hs;
    float r_quad = (c.x < 0.0 && c.y < 0.0) ? tl : ((c.x >= 0.0 && c.y < 0.0) ? tr : ((c.x < 0.0 && c.y >= 0.0) ? bl : 0.0));
    float d_smooth = mb_sd_box(c, hs, r_quad, 1e9);
    float ts = clamp(min(w, h) / 36.0, 0.55, 1.0);
    vec2 q = (lp - vec2(w, h)) / ts;
    if (q.x <= -18.0 && d_smooth > 0.0) return d_smooth;
    if (q.x <= -36.0 || q.y <= -30.0) return d_smooth;
    if (d_smooth <= 0.0 && max(-18.0 - q.x, -11.5 - q.y) * ts >= -d_smooth) return d_smooth;
    vec2 r0 = mb_cbez_dw(q, vec2(0.0, -11.5), vec2(0.0, -5.6), vec2(1.7, -2.2), vec2(4.45, -1.65), 12);
    vec2 r1 = mb_cbez_dw(q, vec2(4.45, -1.65), vec2(5.48, -1.48), vec2(5.45, -0.15), vec2(4.05, 0.0), 6);
    vec2 r2 = mb_cbez_dw(q, vec2(4.05, 0.0), vec2(0.8, 0.0), vec2(-4.2, -0.8), vec2(-7.5, -3.5), 10);
    vec2 r3 = mb_cbez_dw(q, vec2(-7.5, -3.5), vec2(-10.5, -1.2), vec2(-13.8, 0.0), vec2(-18.0, 0.0), 10);
    float ud_t = sqrt(min(min(r0.x, r1.x), min(r2.x, r3.x)));
    if (q.x > -18.0 && q.y > -11.5) {
      int wsum = int(r0.y + r1.y + r2.y + r3.y + 0.5);
      bool in_core = (wsum == 1 || wsum == 3);
      float d_tail = (in_core ? -ud_t : ud_t) * ts;
      return max(d_tail, max(-lp.y, -lp.x));
    }
    if (d_smooth <= 0.0) {
      return max(d_smooth, -ud_t * ts);
    }
    if (q.x > 0.0) {
      return min(d_smooth, ud_t * ts);
    }
    return d_smooth;
  }
  #endif
  #if MB_HAS_LIQUID
  #if MB_HAS_BUBBLE
  #define MB_SD_SINGLE(p, r, rad, pw) sd_bubble_shape(p, r, rad, pw)
  #else
  float mb_sd_single_rr(vec2 p, vec4 r, vec4 rad) {
    if (r.z <= 0.0 || r.w <= 0.0) return 1e6;
    return sd_rr(p, r, rad);
  }
  #define MB_SD_SINGLE(p, r, rad, pw) mb_sd_single_rr(p, r, rad)
  #endif
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 6
  float smin_k(float a, float b, float k) {
    if (k <= 0.0) return min(a, b);
    float h = max(k - abs(a - b), 0.0) / k;
    return min(a, b) - h * h * k * 0.25;
  }
  float sd_group(vec2 p, float k) {
    float d = 1e9;
    for (int i = 0; i < 8; i++) {
      if (i >= u_n) break;
      d = smin_k(d, sd_rr(p, u_shape[i], u_rad[i]), k);
    }
    return d;
  }
  #endif
  #if MB_HAS_LIQUID
  // Integral of linear ramp from 0 to w (contourOffset = 0, width w in device px)
  float mb_contour_int(float t, float w) {
    float u = clamp(t, 0.0, w);
    return u - u * u / (2.0 * w);
  }
  float mb_bevel_F(float t, float w0, float L) {
    if (t <= w0) return t;
    return w0 + L * (1.0 - exp(-(t - w0) / max(L, 0.0001)));
  }
  float mb_bevel_cov(float sd_px, float sc, float w0_pt, float L_pt) {
    float invS = 1.0 / max(sc, 1.0);
    float s0 = max(sd_px - 0.5, 0.0) * invS;
    float s1 = max(sd_px + 0.5, 0.0) * invS;
    if (s1 <= s0) return 0.0;
    return max(sc * (mb_bevel_F(s1, w0_pt, L_pt) - mb_bevel_F(s0, w0_pt, L_pt)), 0.0);
  }
  #endif
  #if MB_HAS_DROPLET
  float mb_snell_intersect(float s, float ior, float H_opt) {
    float invLen = inversesqrt(1.0 + s * s);
    float cosI = invLen;
    float sinI = abs(s) * invLen;
    float eta = 1.0 / ior;
    float sinT = sinI * eta;
    float cosT = sqrt(max(1.0 - sinT * sinT, 0.0001));
    float k = eta * cosI - cosT;
    float Tr = k * (s * invLen);
    float Tz = -eta + k * invLen;
    return H_opt * (Tr / max(-Tz, 0.0001));
  }
  vec2 mb_droplet_snell(float d, float rawAmount, float halfMinor, int role, float ior) {
    float hs = clamp(halfMinor / 19.2, 0.72, 1.25);
    float refScale = clamp(rawAmount / 9.0, 0.0, 2.0);
    float medialTaper = 1.0 - smoothstep(0.68 * halfMinor, 0.96 * halfMinor, d);
    float s_lip = 0.0;
    float s_cap = 0.0;
    float H_opt = 0.0;
    if (role == 1) {
      float r_lip = 5.0 * hs;
      float L_lip = 1.15 * hs;
      s_lip = 10.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;
      H_opt = 9.4 * hs * refScale;
    } else if (role == 2) {
      float r_lip = 3.8 * hs;
      float L_lip = 0.52 * hs;
      s_lip = 6.3 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;
      float u = max(d - 1.20 * hs, 0.0) / (2.80 * hs);
      s_cap = 1.28 * 1.847264 * u * u * exp(-u) * medialTaper;
      H_opt = 10.6 * hs * refScale;
    } else if (role == 3) {
      float r_lip = 2.15 * hs;
      float L_lip = 0.42 * hs;
      s_lip = 14.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;
      float u = max(d - 1.95 * hs, 0.0) / (1.80 * hs);
      float capCut = 1.0 - smoothstep(7.5 * hs, 10.5 * hs, d);
      s_cap = 1.16 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;
      H_opt = 10.6 * hs * refScale;
    } else if (role == 5) {
      float r_lip = 12.0 * hs;
      float L_lip = 4.6 * hs;
      s_lip = 2.6 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;
      H_opt = 5.4 * hs * min(refScale, 1.5);
    } else {
      float r_lip = 4.4 * hs;
      float L_lip = 1.75 * hs;
      s_lip = 1.45 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;
      float u = max(d - 2.6 * hs, 0.0) / (2.4 * hs);
      float capCut = 1.0 - smoothstep(8.5 * hs, 12.0 * hs, d);
      s_cap = 0.55 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;
      H_opt = 3.2 * hs * min(refScale, 1.5);
    }
    return vec2(mb_snell_intersect(s_lip - s_cap, ior, H_opt), s_lip);
  }
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 5 || MB_HAS_LIQUID
  vec4 backdrop4(vec2 p) {
    return textureLod(u_bd, clamp(p * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw), 0.0);
  }
  vec3 backdrop(vec2 p) {
    return backdrop4(p).rgb;
  }
  float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
  #endif
  // A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,
  // it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s
  // where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).
  highp float mb_qpx(highp float c, highp float s) {
    highp float p = c * s;
    if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;
    return floor(p * 64.0 + 0.5) / 64.0;
  }
  highp vec4 mb_qpx4(highp vec4 c, highp float s) { return vec4(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s)); }
  // The point and clip a rounded clip is worked out from: where cp is the pixel itself (px_clip), its middle fpx less the
  // clip's corner, both in pixels and the clip quantized (mb_qpx4), so a pixel and its clip moved whole pixels together
  // are covered the same to the bit.
  vec4 mb_clip_at(vec4 c, vec2 cp, vec2 fpx, bool px_clip, out vec2 lp) {
    if (!px_clip) { lp = cp; return c; }
    vec4 cq = mb_qpx4(c, u_scale);
    lp = (fpx - cq.xy) / u_scale;
    return vec4(0.0, 0.0, (cq.zw - cq.xy) / u_scale);
  }
  #ifndef MB_PLAIN_CLIP
  // how much of the pixel at p its rounded clip keeps (r: the corners' radii, top left, then clockwise; s: how smooth
  // each is), its edge covered as a box's own (0.5 - d * scale), so what it cuts meets the ground of the box that cuts it
  float clip_cover(vec2 p, vec4 c, vec4 r, vec4 s, float scale) {
    #ifdef MB_COMPACT
    float band = 1.0 + 2.0 / scale;
    float d = mb_sd_clip(p, c, vec4(0.0), vec4(0.0), band);
    vec2 hs = max((c.zw - c.xy) * 0.5, vec2(0.0));
    vec2 tl = p - c.xy, br = c.zw - p;
    for (int i = 0; i < 4; ++i) {
      if (r[i] > 0.0) {
        float lim = r[i] * (s[i] < 0.0 ? 1.0 : (s[i] >= 1.0 ? 1.25 : 1.75));
        bool left = i == 0 || i == 3, top = i < 2;
        if ((left ? tl.x : br.x) < lim && (top ? tl.y : br.y) < lim) {
          vec2 corner = vec2(left ? c.x : c.z, top ? c.y : c.w);
          vec2 inward = vec2(left ? 1.0 : -1.0, top ? 1.0 : -1.0);
          d = max(d, mb_clip_corner(p, corner, inward, hs, r[i], s[i], band));
        }
      }
    }
    #else
    float d = mb_sd_clip(p, c, r, s, 1.0 + 2.0 / scale);
    #endif
    return clamp(0.5 - d * scale, 0.0, 1.0);
  }
  #endif
  #if ONE_KIND < 0 || ONE_KIND == 10
  float mb_sd_quad_bezier(vec2 pos, vec2 A, vec2 B, vec2 C) {
    vec2 a = B - A;
    vec2 b = A - 2.0 * B + C;
    vec2 c = a * 2.0;
    vec2 d = A - pos;
    vec2 ac = C - A;
    float bb = dot(b, b);
    float t_lin = clamp(dot(pos - A, ac) / max(dot(ac, ac), 1e-12), 0.0, 1.0);
    // Collinear fallback for normalized [0,1] coords (residual <= ~1.25e-6 * chord length)
    if (bb <= 1e-10 * max(dot(a, a), 1e-8)) {
      return length(pos - A - ac * t_lin);
    }
    vec2 vl = d + (c + b * t_lin) * t_lin;
    float bestT = t_lin;
    float res = dot(vl, vl);
    float kk = 1.0 / bb;
    float kx = kk * dot(a, b);
    float ky = kk * (2.0 * dot(a, a) + dot(d, b)) / 3.0;
    float kz = kk * dot(d, a);
    float p = ky - kx * kx;
    float p3 = p * p * p;
    float q = kx * (2.0 * kx * kx - 3.0 * ky) + kz;
    float h = q * q + 4.0 * p3;
    if (h >= 0.0) {
      float sh = sqrt(h);
      vec2 x = (vec2(sh, -sh) - q) * 0.5;
      vec2 uv = sign(x) * pow(max(abs(x), vec2(1e-20)), vec2(1.0 / 3.0));
      float t = clamp(uv.x + uv.y - kx, 0.0, 1.0);
      vec2 v = d + (c + b * t) * t;
      float dd = dot(v, v);
      if (dd < res) { res = dd; bestT = t; }
    } else {
      float z = sqrt(-p);
      float denom = min(p * z * 2.0, -1e-12);
      float ang = acos(clamp(q / denom, -1.0, 1.0)) / 3.0;
      float m = cos(ang);
      float n = sin(ang) * 1.732050808;
      float t0 = clamp((m + m) * z - kx, 0.0, 1.0);
      float t1 = clamp((-n - m) * z - kx, 0.0, 1.0);
      float t2 = clamp((n - m) * z - kx, 0.0, 1.0);
      vec2 v0 = d + (c + b * t0) * t0;
      vec2 v1 = d + (c + b * t1) * t1;
      vec2 v2 = d + (c + b * t2) * t2;
      float d0 = dot(v0, v0), d1 = dot(v1, v1), d2 = dot(v2, v2);
      if (d0 < res) { res = d0; bestT = t0; }
      if (d1 < res) { res = d1; bestT = t1; }
      if (d2 < res) { res = d2; bestT = t2; }
    }
    // 2 safeguarded Newton-Raphson steps eliminate float32 Cardano cancellation on shallow curves
    for (int ni = 0; ni < 2; ni++) {
      vec2 vn = d + (c + b * bestT) * bestT;
      vec2 dp = c + 2.0 * b * bestT;
      float fp = dot(dp, dp) + 2.0 * dot(vn, b);
      if (fp > 1e-12) {
        float nt = clamp(bestT - dot(vn, dp) / fp, 0.0, 1.0);
        vec2 nv = d + (c + b * nt) * nt;
        float nd = dot(nv, nv);
        if (nd < res) { res = nd; bestT = nt; } else { break; }
      } else { break; }
    }
    return sqrt(res);
  }
  #endif
  // what it shows at p, as if uncut
  void shade(vec2 p, float fade_r, float cover) {
    bool axis_aligned = dot(v_rot.xy, v_rot.xy) == 0.0;
    vec2 screen_px = vec2(gl_FragCoord.x, u_top - gl_FragCoord.y) + u_origin * u_scale;
    vec2 local_px = screen_px - v_rot.zw, size_px = v_rect.zw * u_scale;
    int kind = (MB_SINGLE_LIQUID != 0) ? 6 : (ONE_KIND >= 0 ? ONE_KIND : int(v_p.y + 0.5));
    #if ONE_KIND < 0 || ONE_KIND == 9
    // a native view's hole: covered as a box's own edge (mb_sd_box: its smooth or circular corners), erased by that
    // cover (drawn destination-out), so its edge meets the element under the canvas without steps
    if (kind == 9) { vec2 hh = v_rect.zw * 0.5; vec2 hq = p - v_rect.xy - hh; float a = clamp(0.5 - mb_sd_box(hq, hh, mb_corner_of(hq, v_rr), 1.0 + 2.0 / u_scale) * u_scale, 0.0, 1.0); if (a <= 0.0) discard; o = vec4(0.0, 0.0, 0.0, a * v_color.a); return; }
    #endif
    vec4 col = v_color;
    #if ONE_KIND < 0 || ONE_KIND == 18
    if (kind == 18) {
      vec2 lp = p - v_rect.xy;
      float a = mb_quad_cover(lp, v_c2.xy * v_rect.zw, v_c2.zw * v_rect.zw, v_rr.xy * v_rect.zw, v_rr.zw * v_rect.zw, int(v_p.x + 0.5), u_scale);
      o = vec4(col.rgb, 1.0) * (col.a * a);
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 10
    if (kind == 10) {
      // stroke type in p.z: segment (0), quadratic Bezier (1), circular arc (2)
      // Evaluate in rect-local coordinates (translation-stable to ~1 ulp of world coords).
      vec2 lp = p - v_rect.xy;
      float d;
      if (v_p.z > 1.5) {
        vec2 q0 = lp - v_rr.xy;
        vec2 q = vec2(abs(-q0.x * v_c2.y + q0.y * v_c2.x), q0.x * v_c2.x + q0.y * v_c2.y);
        vec2 sc = v_c2.zw;
        float ra = v_rr.z;
        bool cap = (sc.x <= 0.0 && sc.y > 0.0) || (sc.y * q.x > sc.x * q.y);
        d = (cap ? length(q - sc * ra) : abs(length(q) - ra)) - v_p.x;
      } else if (v_p.z > 0.5) {
        float s = max(max(v_rect.z, v_rect.w), 1.0);
        vec2 sz = v_rect.zw / s;
        d = mb_sd_quad_bezier(lp / s, v_c2.xy * sz, v_rr.xy * sz, v_c2.zw * sz) * s - v_p.x;
      } else {
        vec2 a = v_c2.xy * v_rect.zw, c = v_c2.zw * v_rect.zw;
        vec2 ab = c - a;
        float h = clamp(dot(lp - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);
        d = length(lp - a - ab * h) - v_p.x;
      }
      o = vec4(col.rgb, 1.0) * col.a * clamp(0.5 - d * u_scale, 0.0, 1.0);
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 1 || ONE_KIND == 3 || ONE_KIND == 7 || ONE_KIND == 11
    if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
      // within its own cell (c2: where in the atlas, in texels), however its rect is stretched or turned: a sample
      // past the cell's edge texels would blend in what lies beside it (another glyph, one left from before the
      // atlas started over). One drawn as big as its picture, not turned, its corner on a pixel: each pixel its
      // texel's centre, as win_render.cpp takes it (worked out of where it is across the rect, a float's division
      // took a texel's neighbour in where its rounding fell, at 3, 2.625 and 1.5 pixels a point and far across)
      vec2 off = abs(v_rect.zw * u_scale - v_c2.zw);
      vec2 r0 = v_rect.xy * u_scale, r0i = floor(r0 + 0.5);
      bool exact = v_p.x == 0.0 && max(off.x, off.y) <= 0.05 && max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05;
      bool local_glyph = u_blur_layer && axis_aligned && (kind == 1 || kind == 3);
      vec2 tex = exact ? floor((local_glyph ? screen_px : p * u_scale) - r0i) + 0.5
          : (local_glyph ? local_px / size_px : (p - v_rect.xy) / v_rect.zw) * v_c2.zw;
      float layer = max(floor(v_c2.y / ${ATLAS}.0), 0.0);
      vec2 at = vec2(v_c2.x, v_c2.y - layer * ${ATLAS}.0);
      vec2 uv = clamp(at + tex, at + 0.5, at + v_c2.zw - 0.5) / ${ATLAS}.0;
      vec4 t = texture(u_atlas, vec3(uv, layer));
      // Only true kind-1 glyphs support horizontal text gradients; kind-11 icons sharing ONE_KIND=1 may carry a
      // non-zero offset in v_p.w and must not be mistaken for gradient text.
      if (kind == 1 && int(v_p.y + 0.5) == 1 && v_p.w > 0.5) {
        float gt = clamp(local_glyph ? local_px.x / max(size_px.x, 1e-6) : (p.x - v_rect.x) / max(v_rect.z, 1e-6), 0.0, 1.0);
        vec4 c0 = vec4(col.rgb * col.a, col.a);
        vec4 c1 = vec4(v_rr.rgb * v_rr.a, v_rr.a);
        o = mix(c0, c1, gt) * t.a;
        return;
      }
      #if ONE_KIND < 0 || ONE_KIND == 1 || ONE_KIND == 11
      if ((kind == 11 || int(v_p.y + 0.5) == 11) && v_pad.w == 0.0 && (v_pad.y != 0.0 || v_pad.z != 0.0)) {
        vec2 guv = (p - v_rect.xy) / max(v_rect.zw, vec2(1e-6));
        float gt = clamp(v_pad.x + guv.x * v_pad.y + guv.y * v_pad.z, 0.0, 1.0);
        vec4 c0 = vec4(col.rgb * col.a, col.a);
        vec4 c1 = vec4(v_rr.rgb * v_rr.a, v_rr.a);
        vec4 gf = mix(c0, c1, gt);
        gf.rgb = clamp(gf.rgb + vec3(mb_dither(p * u_scale) * gf.a / 255.0), vec3(0.0), vec3(gf.a));
        o = gf * t.a;
        return;
      }
      #endif
      if (kind == 3 && (int(u_gamut + 0.5) & 1) != 0) t = mb_srgb_premul_to_p3(t);
      if (kind == 3 && v_p.w > 0.0) t.rgb = mix(t.rgb, vec3(dot(t.rgb, mb_luma_weights(u_gamut))), v_p.w);
      o = (kind == 1 || kind == 7 || kind == 11) ? vec4(col.rgb, 1.0) * (t.a * col.a) : t * col.a;
      return;
    }
    #endif
    #if MB_HAS_LIQUID
    if (kind == 6) {
      // Copyright 2025, Tim Lehmann for whynotmake.it. Adapted from flutter_liquid_glass
      // liquid_glass_final_render_core.glsl, Apache-2.0.
      float k = v_pad.w;
      #if ONE_KIND != 6
      vec4 s_rr = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);
      #endif
      float d;
      float halfMinor = 1e9;
      vec2 extSpineVec = vec2(0.0, 0.0);
      bool analytic_grad = false;
      vec2 a_normal = vec2(0.0, 0.0);
      #if MB_SINGLE_LIQUID
      vec2 hs = v_rect.zw * 0.5;
      halfMinor = min(hs.x, hs.y);
      vec2 ct = v_rect.xy + hs;
      vec2 ch = max(hs - vec2(halfMinor, halfMinor), vec2(0.0, 0.0));
      extSpineVec = p - clamp(p, ct - ch, ct + ch);
      #ifdef MB_COMPACT
      bool interior = false;
      d = 0.0;
      #endif
      if (v_pad.w >= -0.5 && v_rect.z > 0.0 && v_rect.w > 0.0) {
        float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);
        float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;
        vec2 rel = p - ct;
        vec2 ap = abs(rel);
        float dx = ap.x - hs.x;
        float dy = ap.y - hs.y;
        if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {
          d = dy;
          a_normal = vec2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);
          analytic_grad = true;
        } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {
          d = dx;
          a_normal = vec2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);
          analytic_grad = true;
        } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {
          d = max(dx, dy);
      #ifdef MB_COMPACT
          interior = true;
        }
      }
      if (!analytic_grad && !interior) d = MB_SD_SINGLE(p, v_rect, s_rr, v_pad.w);
      #else
        } else {
          d = MB_SD_SINGLE(p, v_rect, s_rr, v_pad.w);
        }
      } else {
        d = MB_SD_SINGLE(p, v_rect, s_rr, v_pad.w);
      }
      #endif
      #else
      #if ONE_KIND != 6
      if (k <= 0.0) {
        vec2 hs = v_rect.zw * 0.5;
        halfMinor = min(hs.x, hs.y);
        vec2 ct = v_rect.xy + hs;
        vec2 ch = max(hs - vec2(halfMinor, halfMinor), vec2(0.0, 0.0));
        extSpineVec = p - clamp(p, ct - ch, ct + ch);
        if (v_pad.w >= -0.5 && v_rect.z > 0.0 && v_rect.w > 0.0) {
          float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);
          float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;
          vec2 rel = p - ct;
          vec2 ap = abs(rel);
          float dx = ap.x - hs.x;
          float dy = ap.y - hs.y;
          if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {
            d = dy;
            a_normal = vec2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);
            analytic_grad = true;
          } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {
            d = dx;
            a_normal = vec2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);
            analytic_grad = true;
          } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {
            d = max(dx, dy);
          } else {
            d = sd_bubble_shape(p, v_rect, s_rr, v_pad.w);
          }
        } else {
          d = sd_bubble_shape(p, v_rect, s_rr, v_pad.w);
        }
      } else
      #endif
      {
        d = 1e9;
        for (int i = 0; i < 8; i++) {
          if (i >= u_n) break;
          float di = sd_rr(p, u_shape[i], u_rad[i]);
          vec2 hsi = u_shape[i].zw * 0.5;
          float hi = min(hsi.x, hsi.y);
          vec2 cti = u_shape[i].xy + hsi;
          vec2 chi = max(hsi - vec2(hi, hi), vec2(0.0, 0.0));
          vec2 vi = p - clamp(p, cti - chi, cti + chi);
          if (i == 0) {
            d = di;
            halfMinor = hi;
            extSpineVec = vi;
          } else {
            float h = max(k - abs(d - di), 0.0) / k;
            float w = d < di ? 0.5 * h : 1.0 - 0.5 * h;
            d = min(d, di) - h * h * k * 0.25;
            halfMinor = mix(halfMinor, hi, w);
            extSpineVec = mix(extSpineVec, vi, w);
          }
        }
      }
      #endif
      halfMinor = max(halfMinor, 1.0);
      float sd_px = -d * u_scale;
      float materialAlpha = clamp(sd_px + 0.5, 0.0, 1.0);
      float edgeW = max(0.90 * u_scale, 2.6);
      float outward = -sd_px;
      float ext_cov = (outward > -0.5) ? (mb_contour_int(max(outward + 0.5, 0.0), edgeW)
                    - mb_contour_int(max(outward - 0.5, 0.0), edgeW)) : 0.0;
      if (materialAlpha < 0.01 && ext_cov < 0.01) discard;
      #if !MB_HAS_REG_LIQUID
      const float regMix = 0.0;
      const bool is_clear = true;
      bool is_adaptive = false;
      float spot_raw = (v_c2.z < -0.5) ? (-v_c2.z - 1.0) : v_c2.z;
      const bool is_dark = false;
      float clearVeil = smoothstep(0.005, 0.102, col.a);
      #elif !MB_HAS_CLEAR_LIQUID
      float regMix = smoothstep(0.105, 0.305, col.a);
      const bool is_clear = false;
      bool is_adaptive = v_c2.z < -0.5;
      float spot_raw = is_adaptive ? (-v_c2.z - 1.0) : v_c2.z;
      bool is_dark = (luma(col.rgb) < 0.35);
      const float clearVeil = 0.0;
      #else
      float regMix = smoothstep(0.105, 0.305, col.a);
      bool is_clear = (regMix <= 0.0);
      bool is_adaptive = v_c2.z < -0.5;
      float spot_raw = is_adaptive ? (-v_c2.z - 1.0) : v_c2.z;
      bool is_dark = (!is_clear && luma(col.rgb) < 0.35);
      float clearVeil = is_clear ? smoothstep(0.005, 0.102, col.a) : 0.0;
      #endif
      #if MB_HAS_DROPLET
      float droplet = is_clear ? (1.0 - clearVeil) : 0.0;
      #if MB_SINGLE_LIQUID
      bool is_drop = (droplet > 0.001);
      #else
      bool is_drop = (droplet > 0.001) && (k <= 0.0);
      #endif
      #endif
      float inward = max(-d, 0.0);
      // Negative bezel opts into whole-aperture medial-spine convex-dome minification;
      // abs(v_c2.y) intentionally keeps |bezel| as the interior fog/bevel-shadow width.
      bool convexDome = (v_c2.y < 0.0);
      float rawBevel = abs(v_c2.y);
      float rawAmount = max(v_pad.y, 0.0);
      float colChroma = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);
      float solidFade = 1.0 - smoothstep(0.88, 0.99, col.a);
      float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));
      float clearBevel = min(rawBevel * lensScale, halfMinor * 0.72);
      float clearAmount = min(rawAmount * lensScale, halfMinor * 0.58);
      float regBevel = min(rawBevel * 0.90, 0.58 * halfMinor);
      float regAmount = min(rawAmount * 0.96, 0.88 * halfMinor);
      float bevel = mix(clearBevel, regBevel, regMix);
      float amount = mix(clearAmount, regAmount, regMix);
      vec2 surfaceNormal = vec2(0.0, 0.0);
      float shortening = 0.0;
      vec2 disp = vec2(0.0, 0.0);
      #if MB_HAS_DROPLET
      bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0) || is_drop;
      #else
      bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0);
      #endif
      if (need_grad) {
        if (analytic_grad) {
          surfaceNormal = a_normal;
          shortening = 1.0;
        } else {
          float e = 0.5;
          #if MB_SINGLE_LIQUID
          #ifdef MB_COMPACT
          vec4 distances = vec4(0.0);
          for (int i = 0; i < 4; ++i) {
            float delta = (i & 1) == 0 ? e : -e;
            vec2 offset = i < 2 ? vec2(delta, 0.0) : vec2(0.0, delta);
            distances[i] = MB_SD_SINGLE(p + offset, v_rect, s_rr, v_pad.w);
          }
          vec2 grad = (distances.xz - distances.yw) / (2.0 * e);
          #else
          vec2 grad = vec2(
              MB_SD_SINGLE(p + vec2(e, 0.0), v_rect, s_rr, v_pad.w) - MB_SD_SINGLE(p - vec2(e, 0.0), v_rect, s_rr, v_pad.w),
              MB_SD_SINGLE(p + vec2(0.0, e), v_rect, s_rr, v_pad.w) - MB_SD_SINGLE(p - vec2(0.0, e), v_rect, s_rr, v_pad.w)
            ) / (2.0 * e);
          #endif
          #elif ONE_KIND == 6
          vec2 grad = vec2(
              sd_group(p + vec2(e, 0.0), k) - sd_group(p - vec2(e, 0.0), k),
              sd_group(p + vec2(0.0, e), k) - sd_group(p - vec2(0.0, e), k)
            ) / (2.0 * e);
          #else
          vec2 grad = k <= 0.0
            ? vec2(
                sd_bubble_shape(p + vec2(e, 0.0), v_rect, s_rr, v_pad.w) - sd_bubble_shape(p - vec2(e, 0.0), v_rect, s_rr, v_pad.w),
                sd_bubble_shape(p + vec2(0.0, e), v_rect, s_rr, v_pad.w) - sd_bubble_shape(p - vec2(0.0, e), v_rect, s_rr, v_pad.w)
              ) / (2.0 * e)
            : vec2(
                sd_group(p + vec2(e, 0.0), k) - sd_group(p - vec2(e, 0.0), k),
                sd_group(p + vec2(0.0, e), k) - sd_group(p - vec2(0.0, e), k)
              ) / (2.0 * e);
          #endif
          float gradLen = length(grad);
          surfaceNormal = gradLen > 0.0001 ? grad / gradLen : vec2(0.0, 0.0);
          shortening = sqrt(clamp(gradLen, 0.0, 1.0));
        }
        if (!convexDome && inward < bevel && bevel > 0.001 && amount > 0.0) {
          float bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);
          // iOS 27.0 Glass::clear() inverted-refraction caustic spans ~73% of 14pt bevel (2.20x rawAmount).
          float clearVeilR = smoothstep(0.005, 0.102, col.a) * (1.0 - smoothstep(0.001, 0.008, abs(v_p.w))) * (1.0 - regMix);
          float clearBevelX = pow(bevelX, mix(1.0, 0.78, clearVeilR));
          float clearAmt = amount * mix(1.0, 2.20, clearVeilR);
          float clearMag = clearAmt * (1.0 - sqrt(max(1.0 - clearBevelX * clearBevelX, 0.0))) * shortening;
          float regMag = amount * (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0))) * shortening;
          float mag = mix(clearMag, regMag, regMix);
          disp = surfaceNormal * (-mag);
        }
      }
      if (convexDome && rawAmount > 0.0) {
        float domeR = max(halfMinor, 1.0);
        float sl = length(extSpineVec);
        float rFrac = clamp(sl / domeR, 0.0, 1.0);
        vec2 domeDir = sl > 0.0001 ? (extSpineVec / sl) : vec2(0.0, 0.0);
        disp = domeDir * min(rawAmount, domeR * 0.70) * (0.35 * rFrac + 0.65 * rFrac * rFrac);
      }
      int dropRole = (v_p.w <= -8.0) ? int(floor((-v_p.w + 4.0) / 16.0)) : 0;
      float rawZoomDelta = (v_p.w <= -8.0) ? ((-v_p.w) - float(dropRole) * 16.0) : ((v_p.w < 0.0) ? (-v_p.w) : 0.0);
      float lensZoom = clamp(1.0 + rawZoomDelta, 1.0, 3.0);
      vec2 sampleBase = p;
      if (lensZoom > 1.0001) {
        #if MB_SINGLE_LIQUID
        vec2 zoomC = v_rect.xy + v_rect.zw * 0.5;
        #elif ONE_KIND == 6
        vec2 zoomC = (u_gb.xy + u_gb.zw) * 0.5;
        #else
        vec2 zoomC = (k <= 0.0) ? (v_rect.xy + v_rect.zw * 0.5) : ((u_gb.xy + u_gb.zw) * 0.5);
        #endif
        float zoomMask = (dropRole == 4) ? smoothstep(0.22, 0.52, inward / halfMinor) : 1.0;
        float invZoom = mix(1.0, 1.0 / lensZoom, zoomMask);
        sampleBase = zoomC + (p - zoomC) * invZoom;
      }
      #if MB_HAS_DROPLET
      bool isRoleSlid = (dropRole == 1);
      bool isRoleSw = (dropRole == 2);
      bool isRoleSeg = (dropRole == 3);
      bool isRoleTab = (dropRole == 4);
      bool isRoleLoupe = (dropRole == 5);
      bool isModernDrop = is_drop && (dropRole >= 1) && (dropRole <= 5);
      float snellSLip = 0.0;
      float snellDmag = 0.0;
      float dropHairline = 0.0;
      float pressAmt = 0.0;
      float menAA = 0.0;
      float tabRimS = 0.0;
      if (is_drop) {
        pressAmt = clamp(v_c2.x, 0.0, 1.0);
        dropHairline = (1.0 - smoothstep(0.18, 0.62, inward)) * pressAmt;
        if (isModernDrop) {
          vec2 sn = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, 1.52);
          snellSLip = sn.y;
          snellDmag = clamp(sn.x * shortening, -halfMinor, halfMinor);
          vec2 dropDisp = surfaceNormal * snellDmag;
          if (isRoleSlid && snellSLip > 0.6 && pressAmt > 0.001) {
            menAA = 0.35 * smoothstep(0.6, 2.0, snellSLip) * pressAmt * droplet;
          }
          disp = mix(disp, dropDisp, droplet);
        } else {
          float bevelX = (bevel > 0.001) ? (1.0 - clamp(inward / bevel, 0.0, 1.0)) : 0.0;
          vec2 paraxialDisp = -surfaceNormal * (bevelX * bevelX * 3.6 * pressAmt);
          vec2 dropDisp = mix(paraxialDisp, surfaceNormal * 0.85, dropHairline);
          float dLen = length(dropDisp);
          if (dLen > halfMinor) dropDisp *= (halfMinor / dLen);
          disp = mix(disp, dropDisp, droplet);
        }
      }
      vec3 refractColor;
      if (isModernDrop) {
        // Lifted tab-bar lens (role 4, chroma > 0.04), fitted directly to real iOS 27.0 _UILiquidLensView 3x captures:
        // - Backdrop pass (ClearGlassView) uses pure isotropic zero-at-boundary strictly-monotonic bell magBell
        //   (0 at rimD=0 -> +5.3pt peak at rimD=7.8pt -> 0 at rimD=17.5pt; max slope < 1.0): guarantees C0 zero-gap
        //   upward/downward tab-bar border junction and exact 0.000pt flat crystal interior (rimD >= 17.5pt). Active
        //   icons sit above in their own content_lens (kind == 8) pass for pure outward contour magnification.
        // - Refined subtle chromatic dispersion: silky pastel prism on top/bottom lips, whisper-light on curved sides.
        float rimS = isRoleTab ? clamp((abs(v_pad.z) - 0.04) / 0.12, 0.0, 1.0) * droplet : 0.0;
        tabRimS = rimS;
        float rimW = (rimS > 0.0 && pressAmt > 0.001 && d < 0.25) ? 1.0 - smoothstep(-0.25, 0.25, d) : 0.0;
        if (rimW > 0.0) {
          float rimHs = halfMinor / 36.6;
          float rimD = inward / max(rimHs, 0.001);
          #if MB_SINGLE_LIQUID
          vec2 rimLo = v_rect.xy;
          vec2 rimHi = v_rect.xy + v_rect.zw;
          #else
          vec2 rimLo = (k <= 0.0) ? v_rect.xy : u_gb.xy;
          vec2 rimHi = (k <= 0.0) ? (v_rect.xy + v_rect.zw) : u_gb.zw;
          #endif
          vec2 rimOut = p - (rimLo + rimHi) * 0.5;
          float rimOutL = length(rimOut);
          vec2 rimNv = rimOutL > 0.001 ? normalize(mix(surfaceNormal, rimOut / rimOutL, 0.3)) : surfaceNormal;
          vec2 rimT = vec2(rimNv.y, -rimNv.x);
          float uRim = clamp(rimD / 17.5, 0.0, 1.0);
          float magBell = (uRim > 0.0 && uRim < 1.0) ? (39.0 * pow(uRim, 1.30) * pow(1.0 - uRim, 1.60)) : 0.0;
          vec2 rimDisp = rimNv * (magBell * rimHs * pressAmt);
          float rimM = clamp(0.115 * rimD - 0.08, 0.0, 1.0);
          vec2 rimQ0 = p + rimDisp;
          vec3 rimMid = backdrop(mix(sampleBase + disp, rimQ0, rimS));
          refractColor = rimMid;
          if (rimM < 1.0) {
            float sideScale = 0.20 + 0.80 * rimNv.y * rimNv.y;
            float wR0 = 0.085; float wG0 = 0.380; float wB0 = 0.085;
            vec3 rimAcc = rimMid * vec3(wR0, wG0, wB0);
            float sumR = wR0; float sumG = wG0; float sumB = wB0;
            for (int rk = 1; rk <= 6; rk++) {
              float u = float(rk) / 6.0;
              float wO = 0.05 + 0.36 * u;
              float wG = max(0.0, 0.24 * (1.0 - u / 0.72));
              float tOff = u * 4.9 * sideScale * rimHs * pressAmt;
              float nOff = u * 0.42 * sideScale * rimHs * pressAmt;
              vec2 qA = p + rimDisp + rimNv * nOff + rimT * tOff;
              vec2 qB = p + rimDisp - rimNv * nOff - rimT * tOff;
              vec3 cA = backdrop(mix(sampleBase + disp, qA, rimS));
              vec3 cB = backdrop(mix(sampleBase + disp, qB, rimS));
              rimAcc += vec3(cA.r * wO, (cA.g + cB.g) * wG, cB.b * wO);
              sumR += wO; sumG += 2.0 * wG; sumB += wO;
            }
            rimAcc /= vec3(sumR, sumG, sumB);
            refractColor = mix(rimAcc, rimMid, rimM);
          }
          if (rimW < 1.0) refractColor = mix(backdrop(sampleBase + disp), refractColor, rimW);
        } else if (abs(v_pad.z) > 0.001 && snellSLip > (isRoleLoupe ? 0.05 : 0.15) && pressAmt > 0.001) {
          float iorR = isRoleLoupe ? 1.38 : 1.47;
          float iorB = isRoleLoupe ? 1.70 : 1.58;
          float dispR = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorR).x * shortening;
          float dispB = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorB).x * shortening;
          float caW = (isRoleLoupe ? smoothstep(0.05, 0.40, snellSLip) : smoothstep(0.15, 1.20, snellSLip)) * clamp(abs(v_pad.z) / 0.04, 0.0, 1.0) * droplet;
          float dR = clamp(mix(snellDmag, dispR, caW), -halfMinor, halfMinor);
          float dB = clamp(mix(snellDmag, dispB, caW), -halfMinor, halfMinor);
          vec2 dispR2 = mix(disp, surfaceNormal * dR, droplet);
          vec2 dispB2 = mix(disp, surfaceNormal * dB, droplet);
          refractColor = vec3(
            backdrop(sampleBase + dispR2).r,
            backdrop(sampleBase + disp).g,
            backdrop(sampleBase + dispB2).b
          );
        } else {
          refractColor = backdrop(sampleBase + disp);
        }
      } else if (inward >= bevel || abs(v_pad.z) * (1.0 - regMix) * amount * u_scale <= 0.25) {
        refractColor = backdrop(sampleBase + disp);
      } else {
        float ds = v_pad.z * 0.5 * (1.0 - regMix);
        refractColor = vec3(
          backdrop(sampleBase + disp * (1.0 + ds)).r,
          backdrop(sampleBase + disp).g,
          backdrop(sampleBase + disp * (1.0 - ds)).b
        );
      }
      if (menAA > 0.01) {
        float aaOff = isModernDrop ? 0.25 : 0.35;
        vec2 nOff = surfaceNormal * aaOff;
        vec2 tOff = vec2(-surfaceNormal.y, surfaceNormal.x) * aaOff;
        vec2 mc = sampleBase + disp;
        vec3 menAvg = (backdrop(mc + nOff + tOff) + backdrop(mc + nOff - tOff)
                     + backdrop(mc - nOff + tOff) + backdrop(mc - nOff - tOff)) * 0.25;
        refractColor = mix(refractColor, menAvg, menAA);
      }
      #else
      vec3 refractColor;
      if (inward >= bevel || abs(v_pad.z) * (1.0 - regMix) * amount * u_scale <= 0.25) {
        refractColor = backdrop(sampleBase + disp);
      } else {
        float ds = v_pad.z * 0.5 * (1.0 - regMix);
        refractColor = vec3(
          backdrop(sampleBase + disp * (1.0 + ds)).r,
          backdrop(sampleBase + disp).g,
          backdrop(sampleBase + disp * (1.0 - ds)).b
        );
      }
      #endif
      float bgA = (u_through > 0.5) ? clamp(backdrop4(sampleBase + disp).a, 0.0, 1.0) : 1.0;
      vec3 emission;
      float transmittance;
      float lift;
      float chromaGain;
      float contourStr;
      float contourDirAmt;
      float bevelShadowStr;
      float glintLum;
      float glintFaceGain;
      float glintVib;
      float fogT = 0.0;
      float darkAdGlareW = 0.0;
      float darkMixSaved = 0.0;
      float brightTSaved = 0.0;
      float regExtra = 0.0;
      #if MB_HAS_CLEAR_LIQUID
      if (is_clear) {
        // iOS 27 clear liquid glass: col.a == 0.0 keeps crystal-clear zero-veil optical lens
        // (lifted tab-bar / toggle / slider thumb & loupe), while Glass::clear() (col.a ~ 0.102)
        // matches iOS 27.0 (+32/255 emission, 0.95 transmittance, 1.10 chroma, channel clamp).
        emission = vec3(1.0, 1.0, 1.0) * (0.1255 * clearVeil);
        transmittance = mix(1.0, 0.95, clearVeil);
        lift = 0.0;
        chromaGain = mix(1.08, 1.06, clearVeil);
        contourStr = 0.0;
        contourDirAmt = mix(0.32, 0.77, clearVeil);
        bevelShadowStr = 0.0;
        glintLum = mix(1.85, 1.35, clearVeil);
        glintFaceGain = mix(0.14, 0.25, clearVeil);
        glintVib = mix(2.4, 1.5, clearVeil);
      }
      #endif
      #if MB_HAS_REG_LIQUID
      #if MB_HAS_CLEAR_LIQUID
      else if (is_adaptive) {
      #else
      if (is_adaptive) {
      #endif
        bool is_inverting = (v_p.z < 0.0);
        float val = v_pad.x;
        bool ad_slotted = (v_p.y > 6.1);
        if (u_through > 0.5) val *= bgA;
        float baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));
        if (is_dark) {
          float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
          float denseT = val * solidFade;
          fogT = denseT * 0.65;
          brightTSaved = 0.0;
          regExtra = extra;
          float darkPow = pow(extra, 1.00);
          float darkCPow = pow(extra, 1.05);
          float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));
          vec3 darkEm = mix(vec3((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));
          float darkTrans = mix(0.59, 0.0, darkPow);
          float darkLift = mix(0.55, 0.0, extra);
          float darkChroma = mix(1.05, 0.0, darkCPow);
          emission = darkEm;
          transmittance = mix(darkTrans, min(darkTrans, 0.24), denseT);
          lift = mix(darkLift, 0.10, denseT);
          chromaGain = mix(darkChroma, 0.55, denseT);
          darkAdGlareW = (1.0 - extra);
          contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;
          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
        } else if (is_inverting && ad_slotted) {
          float darkMix = val * solidFade;
          fogT = 0.0;
          darkMixSaved = darkMix;
          float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
          float lightPow = pow(extra, 1.35);
          float lightBaseDens = mix(0.525, 1.0, lightPow);
          float darkDens = baseDens;
          float darkExtra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
          regExtra = mix(extra, darkExtra, darkMix);
          float darkPow = pow(darkExtra, 1.00);
          float darkCPow = pow(darkExtra, 1.05);
          float darkBump = 3.5 * smoothstep(0.0, 0.16, darkExtra) * (1.0 - smoothstep(0.22, 0.38, darkExtra));
          vec3 lightEm = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightBaseDens;
          vec3 darkEm = mix(vec3((34.0 + darkBump) / 255.0), vec3(32.0 / 255.0), pow(darkExtra, 1.5));
          float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));
          emission = mix(lightEm, darkEm, darkMix);
          transmittance = mix(1.0 - lightBaseDens, mix(0.59, 0.0, darkPow), darkMix);
          lift = mix(lightLift, mix(0.55, 0.0, darkExtra), darkMix);
          chromaGain = mix(mix(1.00, 0.0, lightPow), mix(1.05, 0.0, darkCPow), darkMix);
          contourStr = mix(0.43, 0.88, darkMix);
          contourDirAmt = mix(0.77, 1.0, darkMix);
          bevelShadowStr = 0.036;
          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
        } else {
          float denseT = val * solidFade;
          fogT = denseT * 0.60;
          darkMixSaved = 0.0;
          float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
          regExtra = extra;
          float lightPow = pow(extra, 1.35);
          float lightBaseDens = mix(0.525, 1.0, lightPow);
          float lightDens = mix(lightBaseDens, max(lightBaseDens, 0.74), denseT);
          float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));
          emission = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;
          transmittance = 1.0 - lightDens;
          lift = lightLift * (1.0 - 0.5 * denseT);
          chromaGain = mix(mix(1.00, 0.0, lightPow), 0.55, denseT);
          contourStr = 0.43;
          contourDirAmt = 0.77;
          bevelShadowStr = 0.036;
          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
        }
      } else if (is_dark) {
        float darkDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));
        float extra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
        regExtra = extra;
        float darkPow = pow(extra, 1.00);
        float darkCPow = pow(extra, 1.05);
        float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));
        emission = mix(vec3((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));
        transmittance = mix(0.59, 0.0, darkPow);
        lift = mix(0.55, 0.0, extra);
        chromaGain = mix(1.05, 0.0, darkCPow);
        contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;
        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
      } else {
        float baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));
        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
        regExtra = extra;
        float lightPow = pow(extra, 1.35);
        float lightDens = mix(0.525, 1.0, lightPow);
        emission = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;
        transmittance = 1.0 - lightDens;
        lift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));
        chromaGain = mix(1.00, 0.0, lightPow);
        contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;
        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
      }
      if (regMix > 0.001 && fogT > 0.001) {
        vec2 fc = sampleBase + disp;
        float rD = mix(3.2, 4.2, fogT);
        vec3 s1 = backdrop(fc + vec2( rD,  rD));
        vec3 s2 = backdrop(fc + vec2(-rD,  rD));
        vec3 s3 = backdrop(fc + vec2( rD, -rD));
        vec3 s4 = backdrop(fc + vec2(-rD, -rD));
        vec3 lowC = (refractColor * 2.0 + s1 + s2 + s3 + s4) * (1.0 / 6.0);
        float interior = (bevel > 0.001) ? smoothstep(0.30 * bevel, 0.85 * bevel, inward) : 1.0;
        float dampW = interior * (fogT * 0.72) * regMix;
        refractColor = mix(refractColor, lowC, dampW);
      }
      if (regMix > 0.0 && regMix < 1.0) {
        emission = mix(vec3(0.1255, 0.1255, 0.1255), emission, regMix);
        transmittance = mix(0.95, transmittance, regMix);
        lift = mix(0.0, lift, regMix);
        chromaGain = mix(1.06, chromaGain, regMix);
        contourStr = mix(0.0, contourStr, regMix);
        contourDirAmt = mix(0.77, contourDirAmt, regMix);
        bevelShadowStr = mix(0.0, bevelShadowStr, regMix);
        glintLum = mix(1.35, glintLum, regMix);
        glintFaceGain = mix(0.25, glintFaceGain, regMix);
        glintVib = mix(1.5, glintVib, regMix);
      }
      #endif
      vec3 rawRefractColor = refractColor;
      vec3 extRimEnv = refractColor;
      float extRimValid = 0.0;
      float extBlurT = 0.0;
      #if MB_HAS_REG_LIQUID
      float extDensFade = 1.0 - smoothstep(0.35, 0.85, regExtra);
      float extRadLen = length(extSpineVec);
      vec2 extRadDir = extRadLen > 0.001 ? extSpineVec / extRadLen : vec2(0.0, 1.0);
      if (regMix > 0.001 && solidFade > 0.001 && extDensFade > 0.001 && colChroma < 0.16 && inward < 76.0) {
        float extBlur = max(v_p.w, 0.0);
        float extRefrSigned = min(v_pad.y, v_pad.y * (1.0 + abs(v_pad.z)));
        float extRefrGate = smoothstep(-1.0, 0.0, v_pad.y);
        float extMaxReach = max(3.0 * extBlur + extRefrSigned - 2.0, 0.0) * extRefrGate;
        if (extMaxReach > 1.0) {
          extBlurT = smoothstep(2.0, 10.0, extBlur);
          float extBaseValid = smoothstep(1.0, 4.0, extMaxReach) * extDensFade * extRefrGate;
          float extTintGate = 1.0 - smoothstep(0.08, 0.16, colChroma);
          float diffTail = exp(-max(inward - 2.0, 0.0) / 30.0) * (1.0 - smoothstep(52.0, 76.0, inward));
          float radCenterGate = smoothstep(0.18, 0.55, extRadLen / max(halfMinor, 1.0));
          float wideGate = smoothstep(4.0, 10.0, extBlur) * smoothstep(24.0, 48.0, halfMinor) * diffTail * radCenterGate;
          if (wideGate > 0.001) {
            vec2 rDir = extRadDir;
            vec2 tDir = vec2(-rDir.y, rDir.x);
            float dOutNear = inward + min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.60);
            float dOutFar  = inward + min(mix(18.0, 40.0, extBlurT), extMaxReach * 0.88);
            float spread   = min(14.0 + 0.36 * inward, extMaxReach * 0.45);
            float dBack    = min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.45);
            vec3 wNear = backdrop(p + rDir * dOutNear);
            vec3 wFarL = backdrop(p + rDir * dOutFar - tDir * spread);
            vec3 wFarR = backdrop(p + rDir * dOutFar + tDir * spread);
            vec3 wBack = backdrop(p - rDir * dBack);
            vec3 wideAmb = wNear * 0.24 + (wFarL + wFarR) * 0.32 + wBack * 0.12;
            float ambDelta = smoothstep(0.008, 0.052, length(wideAmb - refractColor));
            float ambY = luma(wideAmb);
            vec3 ambCh = wideAmb - vec3(ambY);
            float ambChLen = length(ambCh);
            float refY = luma(refractColor);
            float refChLen = length(refractColor - vec3(refY));
            float neutralRefGate = 1.0 - smoothstep(0.06, 0.16, refChLen);
            float regDarkAmb = is_dark ? (1.0 - brightTSaved) : darkMixSaved;
            float lightHeadroom = min(refY + 0.036 * diffTail * smoothstep(0.01, 0.08, ambChLen) * neutralRefGate, mix(0.995, 0.945, smoothstep(0.015, 0.08, ambChLen)));
            float lightAmbY = clamp(lightHeadroom, 0.0, 0.995);
            vec3 lightAmbD = ambCh * mix(1.00, 1.48, diffTail * neutralRefGate);
            float sLA = 1.0;
            if (lightAmbD.r > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.r); else if (lightAmbD.r < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.r));
            if (lightAmbD.g > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.g); else if (lightAmbD.g < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.g));
            if (lightAmbD.b > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.b); else if (lightAmbD.b < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.b));
            vec3 lightAmbTarget = clamp(vec3(lightAmbY) + lightAmbD * clamp(sLA, 0.0, 1.0), 0.0, 1.0);
            float darkAmbY = clamp(mix(refY, ambY, 0.65) + 0.024 * diffTail * smoothstep(0.01, 0.08, ambChLen), 0.0, 0.995);
            vec3 darkAmbD = ambCh * mix(0.90, 1.12, diffTail);
            float sDA = 1.0;
            if (darkAmbD.r > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.r); else if (darkAmbD.r < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.r));
            if (darkAmbD.g > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.g); else if (darkAmbD.g < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.g));
            if (darkAmbD.b > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.b); else if (darkAmbD.b < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.b));
            vec3 darkAmbTarget = clamp(vec3(darkAmbY) + darkAmbD * clamp(sDA, 0.0, 1.0), 0.0, 1.0);
            vec3 ambTarget = mix(lightAmbTarget, darkAmbTarget, regDarkAmb);
            float ambStr = mix(0.48, 0.30, regDarkAmb) * neutralRefGate;
            float ambW = ambStr * wideGate * extBaseValid * extTintGate * solidFade * regMix * ambDelta * bgA;
            refractColor = mix(refractColor, ambTarget, ambW);
          }
          if (need_grad && inward < 1.3) {
            vec2 rimDirRaw = mix(surfaceNormal, extRadDir, 0.36 * extBlurT);
            float rimDirLen = length(rimDirRaw);
            vec2 rimDir = rimDirLen > 0.001 ? rimDirRaw / rimDirLen : surfaceNormal;
            vec2 pEdge = p + surfaceNormal * inward;
            float dRimNear = min(mix(6.5, 18.0, extBlurT), extMaxReach);
            float dRimFar  = min(mix(10.0, 38.0, extBlurT), extMaxReach);
            vec3 rNear = backdrop(pEdge + rimDir * dRimNear);
            vec3 rFar  = backdrop(pEdge + rimDir * dRimFar);
            extRimEnv = mix(rNear, rFar, mix(0.42, 0.72, extBlurT));
            extRimValid = extBaseValid * shortening * bgA;
          }
        }
      }
      float tintDarkEnv = (1.0 - smoothstep(0.18, 0.55, luma(refractColor))) * bgA;
      float regDarkContour = tintDarkEnv * max(is_dark ? 1.0 : darkMixSaved, smoothstep(0.08, 0.16, colChroma));
      float regExtContour = mix(0.34, 0.85, regDarkContour) * solidFade;
      contourStr = mix(contourStr, regExtContour, regMix);
      #else
      float tintDarkEnv = 0.0;
      #endif
      float Y = luma(refractColor);
      float regDarkOpt = is_dark ? 1.0 : darkMixSaved;
      float transLum = clamp(Y * (1.0 + lift * (1.0 - Y)), 0.0, 1.0);
      float Lt = clamp(transLum * transmittance, 0.0, 1.0);
      float baseLum = Lt;
      float kneeScale = 1.0;
      float darkKneeW = 0.0;
      #if MB_HAS_REG_LIQUID
      // Symmetric monotonic p=4 gentle-knee for non-adaptive Regular overlays (extra > 0.09, e.g. 0x80 Menu/Alert, 0xCC Sheet/Drawer):
      // - Dark overlays (regDarkOpt=1): caps Lt at Lcap=0.295*(1-regExtra) (0x80 Lcap=0.247 -> pure white ~99/255, gray97 ~89/255 vs native 86) while softer chroma knee preserves vivid iOS 27.0 color bleed.
      // - Light overlays (regDarkOpt=0): floors darkness D=max(transmittance-Lt,0) at Dcap=0.205 -> pure black ~202/255 with continuous grayscale translucency.
      // Branchless C1 blend: strictly monotonic in Y and col.a, zero change to 0x67 controls (at frost=0, normal contrast) or adaptive glass.
      float overlayKnee = smoothstep(0.09, 0.16, regExtra) * regMix * (is_adaptive ? 0.0 : 1.0);
      darkKneeW = overlayKnee * regDarkOpt;
      if (overlayKnee > 0.0) {
        float lightKneeW = overlayKnee * (1.0 - regDarkOpt) * bgA;
        float kt = transLum * 2.0;
        float kt2 = kt * kt;
        float kDenom = 1.0 + kt2 * kt2;
        float kInv = pow(kDenom, -0.25);
        float Lc = Lt * kInv;
        float D = max(transmittance - Lt, 0.0);
        float dt = D / 0.205;
        float dt2 = dt * dt;
        float dInv = pow(1.0 + dt2 * dt2, -0.25);
        float Dc = D * dInv;
        baseLum = Lt + (Lc - Lt) * darkKneeW + (max(transmittance - Dc, 0.0) - Lt) * lightKneeW;
        float darkKS = pow(kDenom, -0.075);
        kneeScale = 1.0 + (darkKS - 1.0) * darkKneeW + (dInv - 1.0) * lightKneeW;
      }
      #endif
      vec3 chromaVec = (refractColor - vec3(Y)) * (chromaGain * abs(v_p.z) * kneeScale);
      #if MB_HAS_REG_LIQUID
      if (darkAdGlareW > 0.001) {
        if (baseLum > 0.18) {
          float over = baseLum - 0.18;
          float capped = 0.18 + 0.115 * (over / (over + 0.115));
          float newLum = mix(baseLum, capped, darkAdGlareW);
          chromaVec *= (newLum / max(baseLum, 0.0001));
          baseLum = newLum;
        }
        vec3 testRaw = emission + vec3(baseLum) + chromaVec;
        float peak = max(testRaw.r, max(testRaw.g, testRaw.b));
        if (peak > 0.44) {
          float lum0 = luma(emission) + baseLum;
          float s = clamp((0.44 - lum0) / max(peak - lum0, 0.0001), 0.0, 1.0);
          chromaVec *= mix(1.0, s, darkAdGlareW);
        }
      }
      #endif
      vec3 transmittedColor = vec3(baseLum) + chromaVec;
      vec3 rawBase = emission + transmittedColor;
      // Exact Wave 3 legacy mapping for zero-veil lenses (col.a == 0); channel-clamped saturation for Clear glass
      float maxC = max(rawBase.r, max(rawBase.g, rawBase.b));
      vec3 legacyBase = rawBase;
      if (maxC > 1.0) {
        float lumL = clamp(luma(emission) + baseLum, 0.0, 0.999);
        float sL = clamp((1.0 - lumL) / max(maxC - lumL, 0.0001), 0.0, 1.0);
        legacyBase = vec3(lumL) + (rawBase - vec3(lumL)) * sL;
      }
      legacyBase = clamp(legacyBase, 0.0, 1.0);
      float clearClampW = smoothstep(0.005, 0.102, col.a);
      vec3 baseColor = mix(legacyBase, clamp(rawBase, vec3(0.0), vec3(1.0)), clearClampW);
      #if MB_HAS_REG_LIQUID
      if (regMix > 0.001 && (maxC > 1.0 || min(rawBase.r, min(rawBase.g, rawBase.b)) < 0.0)) {
        float lumR = clamp(luma(emission) + baseLum, 0.001, 0.999);
        vec3 dC = rawBase - vec3(lumR);
        float s = 1.0;
        if (dC.r > 0.0001) s = min(s, (1.0 - lumR) / dC.r);
        else if (dC.r < -0.0001) s = min(s, lumR / (-dC.r));
        if (dC.g > 0.0001) s = min(s, (1.0 - lumR) / dC.g);
        else if (dC.g < -0.0001) s = min(s, lumR / (-dC.g));
        if (dC.b > 0.0001) s = min(s, (1.0 - lumR) / dC.b);
        else if (dC.b < -0.0001) s = min(s, lumR / (-dC.b));
        vec3 regProjected = clamp(vec3(lumR) + dC * clamp(s, 0.0, 1.0), 0.0, 1.0);
        float projMix = mix(0.25, mix(0.08, 0.35, regDarkOpt), smoothstep(0.08, 0.16, regExtra));
        vec3 regMapped = mix(clamp(rawBase, 0.0, 1.0), regProjected, projMix);
        baseColor = mix(baseColor, regMapped, regMix);
      }
      #endif
      float holeTrans = is_dark ? min(transmittance, mix(0.295, 0.247, darkKneeW)) : transmittance;
      float ga = (u_through > 0.5) ? (1.0 - (1.0 - bgA) * clamp(holeTrans, 0.0, 1.0)) : 1.0;
      // Honor explicit chromatic tints (non-neutral) if a caller requests colored liquid glass
      #if MB_HAS_BUBBLE
      bool isTailBubble = (v_pad.w < -0.5);
      #else
      const bool isTailBubble = false;
      #endif
      float prominentT = smoothstep(0.81, 0.85, col.a);
      if (colChroma > 0.08 && col.a > 0.001) {
        float tintW = col.a <= 0.40
          ? col.a * 1.15
          : mix(0.46, 0.98, smoothstep(0.40, 0.58, col.a));
        vec3 prominentBase = mix(baseColor, col.rgb, tintW);
        float prominentGa = mix(ga, 1.0, tintW);
        #if MB_HAS_BUBBLE
        if (isTailBubble && prominentT < 0.999) {
          float tClear = 1.0 - smoothstep(0.54, 0.60, col.a);
          vec3 refChroma = refractColor - vec3(Y);
          vec3 clearGlass = clamp(col.rgb * (0.635 + 0.375 * clamp(Y, 0.0, 1.0)) + refChroma * 0.24, vec3(0.0), vec3(1.0));
          float regTintW = (col.a <= 0.65)
            ? clamp(col.a * (0.67 / 0.65), 0.0, 0.67)
            : mix(0.67, 0.99, clamp((col.a - 0.65) / 0.15, 0.0, 1.0));
          vec3 darkFrost = vec3(34.0 / 255.0) + refractColor * 0.59;
          vec3 lightFrost = vec3(253.0 / 255.0) * 0.525 + refractColor * 0.475;
          vec3 frostedBase = mix(darkFrost, lightFrost, smoothstep(0.20, 0.65, Y));
          vec3 regGlass = clamp(mix(frostedBase, col.rgb, regTintW) + refChroma * mix(0.14, 0.06, clamp((col.a - 0.65) / 0.15, 0.0, 1.0)), vec3(0.0), vec3(1.0));
          vec3 glassColor = mix(regGlass, clearGlass, tClear);
          float glassGa = mix(ga, 1.0, clamp(mix(regTintW, col.a * 1.40, tClear), 0.0, 1.0));
          baseColor = mix(glassColor, prominentBase, prominentT);
          ga = mix(glassGa, prominentGa, prominentT);
        } else
        #endif
        {
          baseColor = prominentBase;
          ga = prominentGa;
        }
      }
      float spot = 0.0;
      if (spot_raw > 0.5) {
        float q = spot_raw - 1.0;
        float qx = floor(q * 0.000244140625);
        float qy = q - qx * 4096.0;
        vec2 gp = v_rect.xy + vec2(qx * 0.5 - 256.0, qy * 0.5 - 256.0);
        float gr = max(min(v_rect.z, v_rect.w) * 1.5, 64.0);
        spot = 1.0 - smoothstep(gr * 0.1, gr, length(p - gp));
        float spotGain = (isTailBubble && colChroma > 0.08 && prominentT < 0.999) ? 0.16 : 0.08;
        baseColor = clamp(baseColor + vec3(spotGain * spot), 0.0, 1.0);
      }
      vec2 rn = vec2(0.0, 0.0);
      float tangency = 0.0;
      if (need_grad) {
        vec2 la = u_glight;
        rn = vec2(
          surfaceNormal.x * la.x + surfaceNormal.y * la.y,
          -surfaceNormal.x * la.y + surfaceNormal.y * la.x
        );
        tangency = abs(rn.x);
      }
      vec3 result = baseColor;
      #if MB_HAS_REG_LIQUID
      // (a) Inner bevel shadow (subtracts only transmittedColor; lightFacing = -rn.y)
      if (bevelShadowStr >= 0.001 && inward < 23.0) {
        float lightFacing = -rn.y;
        float shadowShift = 6.0 * lightFacing;
        float penumbra = 2.0 * shadowShift;
        float bevelLeading = penumbra > 0.001 ? smoothstep(0.0, penumbra, inward) : 1.0;
        float bevelFalloff = 1.0 - smoothstep(0.0, 16.0, inward - shadowShift);
        float wrappedFacing = smoothstep(0.0, 1.0, lightFacing * 0.5 + 0.5);
        float bevelDir = mix(1.0, wrappedFacing, 0.5);
        float bevelShadow = clamp(bevelLeading * bevelFalloff * bevelDir * bevelShadowStr, 0.0, 1.0);
        result = max(result - transmittedColor * bevelShadow, vec3(0.0));
      }
      #endif
      // (b) Glint (clear glass top/bottom specular rim + unified bevel wall for Glass::clear)
      float clearVeilC = smoothstep(0.005, 0.102, col.a);
      if (v_c2.x > 0.01 && inward < 6.0 && regMix < 0.999) {
        float glintProfile = mix(
                           clamp(1.0 - inward / 1.2, 0.0, 1.0) + 0.21 * clamp(1.0 - inward / 4.8, 0.0, 1.0),
                           clamp(1.0 - inward / 1.35, 0.0, 1.0) + 0.24 * clamp(1.0 - inward / 5.5, 0.0, 1.0),
                           clearVeilC);
        float dirLobe = pow(max(1.0 - tangency, 0.0), mix(0.85, 1.35, clearVeilC));
        float lobe = mix(mix(0.30, 0.08, clearVeilC), 1.0, dirLobe);
        #if MB_HAS_DROPLET
        float tabRimAmt = droplet * (isRoleTab ? clamp((abs(v_pad.z) - 0.04) / 0.12, 0.0, 1.0) : 0.0);
        float glintGain = max(0.58 * clearVeilC, 0.44 * tabRimAmt);
        #else
        float glintGain = 0.58 * clearVeilC;
        #endif
        float glint = clamp(v_c2.x * glintGain * lobe * glintProfile + spot * 0.08 * glintProfile, 0.0, 1.0) * (1.0 - regMix);
        float resLum = luma(result);
        vec3 glintTarget = vec3(glintLum) + result * glintFaceGain + (result - vec3(resLum)) * glintVib;
        result = clamp(mix(result, glintTarget, glint), 0.0, 1.0);
        ga = mix(ga, 1.0, glint);
      }
      float clrWallW = clearVeilC * (1.0 - regMix);
      if (clrWallW > 0.001 && inward < 4.0) {
        float clrAcross = pow(max(1.0 - rn.y * rn.y, 0.0), 1.8);
        float clrInvS = 1.0 / max(u_scale, 1.0);
        float clrW0 = mix(max(0.20, 0.50 * clrInvS), max(0.28, 0.75 * clrInvS), clrAcross);
        float clrL  = mix(0.06, 0.12, clrAcross);
        float clrCov = mb_bevel_cov(sd_px, u_scale, clrW0, clrL);
        float clrHair = clamp(clrCov / max(materialAlpha, 0.001), 0.0, 1.0) * clrAcross * clrWallW;
        if (clrHair > 0.001) {
          vec3 clrEnv = backdrop(p + surfaceNormal * 1.2);
          float clrBrightGate = smoothstep(0.55, 0.90, luma(clrEnv)) * 0.55;
          vec3 clrWall = pow(max(clrEnv, vec3(1e-6)), vec3(1.75)) * 0.695;
          result = mix(result, clrWall, clrHair * clrBrightGate);
        }
      }
      #if MB_HAS_REG_LIQUID
      if (regMix > 0.001) {
        float regDark = is_dark ? 1.0 : darkMixSaved;
        float regDarkRim = regDark * tintDarkEnv;
        float tintChroma = smoothstep(0.08, 0.16, colChroma);
        if (v_c2.x > 0.01 && inward < 12.0 && solidFade > 0.001) {
          float along = -rn.y;
          float lit = max(along, 0.0);
          float opp = max(-along, 0.0);
          float lit2 = lit * lit;
          float opp2 = opp * opp;
          float diagPos = max(rn.x * rn.y, 0.0) * 2.0;
          float diagNeg = max(-rn.x * rn.y, 0.0) * 2.0;
          float regLobe = 1.0 * (lit2 * lit2) + mix(0.96, 0.94, regDark) * (opp2 * opp2) + mix(0.22, 0.30, regDark) * (diagPos * diagPos) + mix(0.18, 0.24, regDark) * (diagNeg * diagNeg) + 0.06 * regDark;
          float regCore = exp(-max(0.0, inward - 0.15) / 0.55);
          float regTailLight = exp(-inward / 2.2);
          float regTailDark  = exp(-inward / 3.8);
          float regTail = mix(regTailLight, regTailDark, regDark);
          float resY = luma(result);
          float regEaseLight = 1.0 / max(1.0 - 0.75 * resY, 0.25);
          float regEase = mix(regEaseLight, pow(max(1.0 - resY, 0.0), 0.25), regDarkRim);
          float regRimGain = 1.0 * clamp(v_c2.x / 0.6, 0.0, 1.5);
          float regCoreW = mix(0.21, 0.24, regDark) * (1.0 - tintChroma);
          float regTailW = mix(0.030, 0.055, regDark) * (1.0 - tintChroma);
          float lipY = resY;
          if (inward < 3.0 && regDarkRim < 0.999 && tintChroma < 0.999) {
            vec2 tang = vec2(-surfaceNormal.y, surfaceNormal.x) * 3.0;
            vec3 lt1 = backdrop(sampleBase + disp + tang);
            vec3 lt2 = backdrop(sampleBase + disp - tang);
            float avgBgY = (Y + luma(lt1) + luma(lt2)) * (1.0 / 3.0);
            lipY = clamp(luma(emission) + clamp(avgBgY * (1.0 + lift * (1.0 - avgBgY)) * transmittance, 0.0, 1.0), 0.0, 1.0);
          }
          float brightLip = smoothstep(0.77, 0.92, lipY) * (1.0 - regDarkRim) * (1.0 - tintChroma);
          float lipProfile = exp(-max(0.0, inward - 0.70) / 0.55);
          float tailShort = (v_pad.w < -0.5) ? shortening : 1.0;
          float regRim = (regRimGain * regLobe * (regEase * (regCoreW * regCore + regTailW * regTail) + 0.72 * brightLip * lipProfile) + spot * 0.10 * regCore) * solidFade * regMix * tailShort;
          float regDarkEff = is_dark ? (1.0 - brightTSaved) : darkMixSaved;
          float extRimCoreMask = 1.0 - smoothstep(0.55, 0.95, inward);
          vec3 rimSrc = mix(refractColor, extRimEnv, extRimValid * extRimCoreMask * (1.0 - tintChroma));
          float rimSrcY = luma(rimSrc);
          vec3 rimSrcChroma = rimSrc - vec3(rimSrcY);
          float rimPeak = max(0.0, max(rimSrcChroma.r, max(rimSrcChroma.g, rimSrcChroma.b)));
          float extRimW = extRimValid * extRimCoreMask * (1.0 - tintChroma);
          vec3 rimTarget = clamp(vec3(1.0 - rimPeak * 0.25 * extRimW) + rimSrcChroma * mix(1.0, mix(1.12, 1.40, regDarkEff), extRimW), 0.0, 1.0);
          vec3 neutralRimRes = mix(result, rimTarget, clamp(regRim, 0.0, 1.0));
          float gaRim = mix(ga, 1.0, clamp(regRim, 0.0, 1.0));
          if (extRimValid > 0.001 && inward < 1.2 && tintChroma < 0.999) {
            float extRimGate = smoothstep(0.0, 0.6, v_c2.x);
            float extDiff = smoothstep(0.02, 0.18, length(extRimEnv - rawRefractColor));
            float extLip = exp(-inward / 0.28) * (1.0 - smoothstep(0.65, 1.05, inward));
            float extDir = mix(0.62, 1.0, min(abs(rn.y) * 1.15, 1.0));
            float extY = luma(extRimEnv);
            vec3 extCh = extRimEnv - vec3(extY);
            float lightLum = clamp(mix(0.985, extY, mix(0.24, 0.14, extBlurT)), 0.84, 0.985);
            vec3 lightD = extCh * mix(0.95, 0.55, extBlurT);
            float sL = 1.0;
            if (lightD.r > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.r); else if (lightD.r < -0.0001) sL = min(sL, lightLum / (-lightD.r));
            if (lightD.g > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.g); else if (lightD.g < -0.0001) sL = min(sL, lightLum / (-lightD.g));
            if (lightD.b > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.b); else if (lightD.b < -0.0001) sL = min(sL, lightLum / (-lightD.b));
            vec3 extReflLight = clamp(vec3(lightLum) + lightD * clamp(sL, 0.0, 1.0), 0.0, 1.0);
            float darkLum = clamp(extY * 1.28 + 0.16, 0.0, 0.90);
            vec3 darkD = extCh * mix(2.15, 2.75, extBlurT);
            float sD = 1.0;
            if (darkD.r > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.r); else if (darkD.r < -0.0001) sD = min(sD, darkLum / (-darkD.r));
            if (darkD.g > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.g); else if (darkD.g < -0.0001) sD = min(sD, darkLum / (-darkD.g));
            if (darkD.b > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.b); else if (darkD.b < -0.0001) sD = min(sD, darkLum / (-darkD.b));
            vec3 extReflDark = clamp(vec3(darkLum) + darkD * clamp(sD, 0.0, 1.0), 0.0, 1.0);
            vec3 extRefl = mix(extReflLight, extReflDark, regDarkEff);
            float extMixW = clamp(mix(mix(0.65, 0.52, extBlurT), mix(0.88, 0.86, extBlurT), regDarkEff) * extRimGate * extDir * extLip * extDiff * extRimValid * solidFade * regMix * (1.0 - tintChroma), 0.0, 0.90);
            neutralRimRes = mix(neutralRimRes, extRefl, extMixW);
            gaRim = mix(gaRim, 1.0, extMixW);
          }
          if (tintChroma > 0.001) {
            float stainedT = isTailBubble ? (1.0 - smoothstep(0.81, 0.85, col.a)) : 0.0;
            float lightEnv = smoothstep(0.45, 0.85, Y) * stainedT;
            float tintCore = exp(-inward / 0.80);
            float tintTail = exp(-inward / 3.2);
            float lightRimMask = mix(1.0, smoothstep(0.38, 0.65, inward) * 0.40, lightEnv);
            float tintRimAmt = clamp(regRimGain * regLobe * (0.95 * tintCore + 0.12 * tintTail) * solidFade * regMix * tailShort * lightRimMask, 0.0, 1.0);
            vec3 rLin = pow(max(result, vec3(0.0)), vec3(2.2));
            float brightTint = smoothstep(0.40, 0.70, resY);
            vec3 tintLit = pow(clamp(rLin * (1.0 + mix(1.05, 0.65, brightTint) * tintRimAmt) + vec3(mix(0.007, 0.002, brightTint) * tintRimAmt), vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));
            #if MB_HAS_BUBBLE
            if (stainedT > 0.001) {
              float tReg = smoothstep(0.54, 0.62, col.a);
              float outerDarkW = (1.0 - smoothstep(0.28, 0.58, inward)) * lightEnv * solidFade * regMix;
              tintLit *= mix(1.0, 0.86, outerDarkW);
              float tintPeak = smoothstep(0.38, 0.62, inward) * exp(-max(0.0, inward - 0.65) / 0.55);
              float tintEdge = exp(-inward / 0.55);
              float rimProfile = mix(tintEdge, tintPeak, lightEnv);
              float rimStrength = mix(1.0, 0.82, lightEnv);
              float rimAmt = clamp(regRimGain * (regLobe * 0.68 + 0.10) * rimProfile * rimStrength * solidFade * regMix * stainedT * tailShort, 0.0, 0.68);
              vec3 specCol = clamp(col.rgb * mix(1.65, 1.45, tReg) + vec3(mix(0.24, 0.12, tReg)), vec3(0.0), vec3(1.0));
              tintLit = mix(tintLit, specCol, rimAmt);
            }
            #endif
            result = mix(neutralRimRes, tintLit, tintChroma);
            ga = mix(gaRim, mix(ga, 1.0, tintRimAmt), tintChroma);
          } else {
            result = neutralRimRes;
            ga = gaRim;
          }
        }
      }
      #endif
      #if MB_HAS_DROPLET
      if (isModernDrop) {
        float backdropLuma = clamp(Y, 0.0, 1.0);
        float brightBg = smoothstep(0.35, 0.75, backdropLuma);
        float liftGain = isRoleLoupe ? 0.020 : (isRoleTab ? 0.025 : (isRoleSeg ? 0.014 : 0.098));
        vec3 dropRes = clamp(refractColor + vec3(liftGain * pressAmt * (1.0 - backdropLuma)), 0.0, 1.0);
        float domeScale = clamp(v_rect.w / 38.4, 0.80, 1.35);
        float sizeGate = smoothstep(28.0, 36.0, v_rect.w);
        float roleVol = isRoleLoupe ? 0.0 : (isRoleSeg ? 0.65 : (isRoleTab ? mix(0.32, 0.30, brightBg) : 1.0));
        float upperFace = smoothstep(-0.15, 0.85, -surfaceNormal.y);
        float qTop = (inward - 8.5 * domeScale) / (6.2 * domeScale);
        float topEnv = exp(-qTop * qTop) * upperFace * smoothstep(0.55, 1.80, inward);
        dropRes *= (1.0 - mix(0.20, 0.082, brightBg) * roleVol * sizeGate * pressAmt * topEnv);
        float sideArc = pow(max(abs(surfaceNormal.x), 0.0), 1.6);
        float sideEnv = exp(-max(inward - 1.5, 0.0) / 4.2) * smoothstep(0.25, 1.20, inward);
        dropRes *= (1.0 - mix(0.16, 0.065, brightBg) * (isRoleLoupe ? 0.0 : (isRoleSeg ? 0.55 : (isRoleTab ? mix(0.25, 0.28, brightBg) : 1.0))) * sizeGate * pressAmt * sideArc * sideEnv);
        float lowerFace = smoothstep(0.10, 0.85, surfaceNormal.y);
        float lowEnv = exp(-max(inward - 2.0, 0.0) / 5.5) * smoothstep(0.50, 1.60, inward);
        dropRes = clamp(dropRes + vec3(mix(0.032, 0.025, brightBg) * lowerFace * lowEnv * (isRoleLoupe ? mix(0.65, 0.45, brightBg) : (isRoleSeg ? 0.45 : (isRoleTab ? mix(0.30, 0.60, brightBg) : 1.0))) * sizeGate * pressAmt), 0.0, 1.0);
        // iOS 27 3D crystal dome volume for lifted tab lens (1.4..13.5pt bevel wall + lower caustic; flat center >= 18pt):
        // silky translucent thickness shading strictly in the 1.4..13.5pt bevel wall + luminous lower caustic bounce;
        // flat center plateau (>= 18pt) stays 100% pure optical transparent glass (zero brightness shift, midDiff == 0).
        if (isRoleTab && tabRimS > 0.001 && pressAmt > 0.001 && inward < 14.0) {
          float wallBand = smoothstep(1.4, 4.2, inward) * (1.0 - smoothstep(8.2, 13.5, inward));
          float dirShade = mix(0.38, 1.0, smoothstep(-0.55, 0.75, -surfaceNormal.y) * 0.62 + 0.38 * abs(surfaceNormal.x));
          dropRes *= (1.0 - mix(0.14, 0.036, brightBg) * wallBand * dirShade * pressAmt * tabRimS);
          float botGlow = smoothstep(0.15, 0.90, surfaceNormal.y) * smoothstep(0.8, 2.6, inward) * (1.0 - smoothstep(5.0, 11.0, inward));
          dropRes = clamp(dropRes + vec3(mix(0.044, 0.026, brightBg) * botGlow * pressAmt * tabRimS), 0.0, 1.0);
        }
        // Stage A: Razor-thin inner 3D crystal specular rim (0.9pt crisp white crescent)
        bool isThinLens = isRoleTab || isRoleLoupe;
        if (pressAmt > 0.001 && inward < 12.0) {
          float litTop = max(-surfaceNormal.y, 0.0);
          float litBot = max(surfaceNormal.y, 0.0);
          float lobeFloor = isRoleTab ? mix(0.10, 0.28, tabRimS) : (isRoleLoupe ? 0.14 : 0.05);
          float dirLobe = 0.96 * (litTop * litTop * litTop) + 1.00 * (litBot * litBot * litBot) + lobeFloor;
          float rimStart = isRoleSw ? 0.60 : 0.45;
          float rimPeak  = isRoleSw ? 0.95 : 0.75;
          float rimRise = smoothstep(rimStart, rimPeak, inward);
          float rimInset = max(inward - rimPeak, 0.0);
          float rimEnv = rimRise * (0.90 * exp(-rimInset / 0.36) + 0.12 * exp(-rimInset / 1.15));
          float tabRimBoost = isRoleTab ? mix(0.28, 0.52, tabRimS) : (isRoleLoupe ? 0.34 : 0.24);
          float tabRimBright = isRoleTab ? mix(0.34, 0.58, tabRimS) : (isRoleLoupe ? 0.34 : 0.14);
          float rimStr = mix(tabRimBoost, tabRimBright, brightBg) * dirLobe * rimEnv * pressAmt;
          dropRes = mix(dropRes, vec3(1.0), clamp(rimStr, 0.0, 1.0));
        }
        // Stage B: Slim Apple-exact closed-form analytic 3D bevel wall (precision pearl-silver lip Y~214 on light, never thick black border)
        float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.35);
        float invS = 1.0 / max(u_scale, 1.0);
        float hsWall = clamp(halfMinor / 19.2, 0.72, 1.25);
        float w0_top = (isRoleSw ? 0.30 : (isThinLens ? mix(0.18, 0.20, brightBg) : 0.24)) * hsWall;
        float w0_side = isThinLens ? max(0.24 * hsWall, 0.95 * invS) : max(0.52 * hsWall, 1.55 * invS);
        float w0_eff = mix(w0_top, w0_side, across);
        float L_eff  = (isThinLens ? mix(mix(0.08, 0.13, across), mix(0.10, 0.13, across), brightBg) : mix(0.12, 0.42, across)) * hsWall;
        float wallCov = mb_bevel_cov(sd_px, u_scale, w0_eff, L_eff);
        float wallRaw = clamp(wallCov / max(materialAlpha, 0.001), 0.0, 1.0);
        float wallBlend = wallRaw * (isThinLens ? 0.82 : 0.94) * pressAmt;
        if (wallBlend > 0.001) {
          vec3 envBg = backdrop(p + surfaceNormal * 1.2);
          float envY = luma(envBg);
          float envChroma = max(envBg.r, max(envBg.g, envBg.b)) - min(envBg.r, min(envBg.g, envBg.b));
          float brightEnv = smoothstep(0.35, 0.75, envY);
          float satEnv = smoothstep(0.10, 0.35, envChroma);
          float wallMix = isThinLens ? (wallRaw * mix(mix(0.62, 0.56, tabRimS), mix(0.92, 0.76, tabRimS), brightEnv) * pressAmt) : wallBlend;
          float tabMulDark = mix(0.50, 0.62, tabRimS);
          float tabMulBright = mix(mix(0.79, 0.72, across), mix(0.84, 0.79, across), tabRimS);
          float neutralMul = isThinLens ? mix(tabMulDark, tabMulBright, brightEnv) : mix(0.26, mix(0.80, 0.72, across), brightEnv);
          vec3 neutralTint = envBg * neutralMul;
          vec3 satTint = pow(max(envBg, vec3(0.0001)), vec3(1.25)) * mix(0.72, 0.84, isRoleTab ? tabRimS : 0.0);
          dropRes = mix(dropRes, mix(neutralTint, satTint, satEnv), wallMix);
        }
        // Stage C: Segmented prismatic edge dispersion AFTER Stage B
        if (!isRoleLoupe && pressAmt > 0.001 && inward < 12.0 && abs(v_pad.z) > 0.005) {
          float chromaGate = smoothstep(0.005, 0.04, abs(v_pad.z));
          float pBand = smoothstep(0.45, 0.75, inward) * (1.0 - smoothstep(1.35, 2.20, inward)) * pressAmt * chromaGate * (1.0 - tabRimS);
          float hw = smoothstep(0.35, 0.85, abs(surfaceNormal.x));
          vec3 pDark = mix(vec3(-0.025, 0.015, 0.045), vec3(0.048, 0.012, -0.032), hw);
          vec3 pLight = mix(vec3(-0.085, 0.0, 0.0), vec3(-0.015, -0.075, -0.135), hw);
          vec3 pAdd = mix(pDark, pLight, brightBg);
          dropRes = clamp(dropRes + pAdd * pBand, 0.0, 1.0);
        }
        result = mix(result, dropRes, droplet);
      } else if (is_drop) {
        float backdropLuma = clamp(Y, 0.0, 1.0);
        float brightBg = smoothstep(0.35, 0.75, backdropLuma);
        float liftGain = isRoleTab ? 0.025 : (isRoleSeg ? 0.008 : 0.101);
        float lensLift = liftGain * pressAmt * (1.0 - backdropLuma) * (1.0 - dropHairline);
        result = clamp(result + vec3(lensLift), 0.0, 1.0);
        float domeScale = clamp(v_rect.w / 38.0, 0.85, 1.35);
        float sizeGate = smoothstep(28.0, 36.0, v_rect.w);
        float upperFace = smoothstep(0.0, 0.75, -surfaceNormal.y);
        float qDome = (inward - 9.2 * domeScale) / (5.6 * domeScale);
        float domeEnv = exp(-qDome * qDome) * upperFace * smoothstep(0.65, 1.85, inward);
        float domeStr = mix(0.196, 0.086, brightBg) * sizeGate;
        result *= (1.0 - domeStr * domeEnv * pressAmt);
        float lightSh = smoothstep(0.75, 1.80, inward) * (1.0 - smoothstep(4.5, 8.5, inward))
                      * upperFace * brightBg * sizeGate;
        result *= (1.0 - 0.032 * lightSh * pressAmt);
        if (pressAmt > 0.001 && inward < 12.0) {
          float along = surfaceNormal.y;
          float lit = max(along, 0.0);
          float opp = max(-along, 0.0);
          float lobe = 1.0 * (lit * lit * lit) + 1.0 * (opp * opp * opp) + 0.14;
          float insetPt = max(0.0, inward - 0.60);
          float core = exp(-insetPt / 0.48);
          float shoulder = exp(-insetPt / 1.8);
          float ease = pow(max(1.0 - clamp(luma(result), 0.0, 1.0), 0.0), 0.30);
          float rimGain = isRoleSeg ? 0.85 : (isRoleTab ? 0.75 : 1.0);
          float rimLight = pressAmt * rimGain * lobe * ease * (0.205 * core + 0.025 * shoulder) * (1.0 - dropHairline);
          result = mix(result, vec3(1.0), clamp(rimLight, 0.0, 1.0));
        }
        if (isRoleSeg && pressAmt > 0.01) {
          float prismBand = smoothstep(0.40, 0.80, inward) * (1.0 - smoothstep(1.15, 1.85, inward))
                          * (1.0 - dropHairline) * pressAmt;
          if (prismBand > 0.001) {
            float hW = smoothstep(0.35, 0.85, abs(surfaceNormal.x));
            vec3 rawD = mix(vec3(-0.045, 0.015, 0.030), vec3(0.075, -0.015, -0.060), hW);
            vec3 darkPrism = (rawD - vec3(luma(rawD))) * 0.60 * prismBand;
            vec3 lightPrism = mix(vec3(-0.068, 0.0, 0.0), vec3(-0.055, -0.148, -0.188), hW) * prismBand;
            vec3 pD = mix(darkPrism, lightPrism, brightBg);
            float sP = 1.0;
            if (pD.r > 0.0001) sP = min(sP, (1.0 - result.r) / pD.r); else if (pD.r < -0.0001) sP = min(sP, result.r / (-pD.r));
            if (pD.g > 0.0001) sP = min(sP, (1.0 - result.g) / pD.g); else if (pD.g < -0.0001) sP = min(sP, result.g / (-pD.g));
            if (pD.b > 0.0001) sP = min(sP, (1.0 - result.b) / pD.b); else if (pD.b < -0.0001) sP = min(sP, result.b / (-pD.b));
            result = clamp(result + pD * clamp(sP, 0.0, 1.0), 0.0, 1.0);
          }
        }
        if (dropHairline > 0.001) {
          float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.75);
          float shadeTB = mix(0.047, 0.161, brightBg);
          float shadeEnds = mix(0.063, 0.239, brightBg);
          float shade = mix(shadeTB, shadeEnds, across) * pressAmt;
          result = max(result - vec3(shade * dropHairline), vec3(0.0));
        }
      }
      #endif
      result = clamp(result + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);
      // (c) External dark contour (iOS 27.0: Regular controls place their bevel contour strictly outside the silhouette so circles keep full geometric width)
      float extUseCov = ext_cov;
      float contourDir = mix(1.0, tangency, contourDirAmt);
      #if MB_HAS_REG_LIQUID
      if (outward > -0.5 && regMix > 0.001 && solidFade > 0.001) {
        float extAcross = pow(max(1.0 - rn.y * rn.y, 0.0), mix(1.6, 2.2, regDarkContour));
        float extRegDir = mix(mix(0.30, 1.0, extAcross), extAcross, regDarkContour);
        float extW0 = mix(0.28, 0.36, extAcross);
        float extL  = mix(0.08, 0.14, extAcross);
        float regExtCov = mb_bevel_cov(outward, u_scale, extW0, extL);
        extUseCov = mix(ext_cov, regExtCov, regMix);
        contourDir = mix(contourDir, extRegDir, regMix);
      }
      #endif
      float extTintSuppress = isTailBubble ? mix(1.0 - smoothstep(0.08, 0.16, colChroma), 1.0, prominentT) : 1.0;
      float extA = extUseCov * contourStr * contourDir * extTintSuppress * v_c2.w;
      float visA = materialAlpha * v_c2.w;
      if (u_through > 0.5) ga = max(ga, max(result.r, max(result.g, result.b)));
      float outA = clamp(visA * ga + extA, 0.0, 1.0) * cover;
      if (u_through > 1.5) {
        float covA = clamp(visA + extA, 0.0, 1.0) * cover;
        float eraseK = (1.0 - outA > 1e-4 && cover > 1e-4) ? clamp((covA - outA) / (1.0 - outA), 0.0, 1.0) / cover : 0.0;
        o = vec4(0.0, 0.0, 0.0, eraseK);
        return;
      }
      o = vec4(result * visA, clamp(visA * ga + extA, 0.0, 1.0));
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 8
    if (kind == 8) {
      vec4 s_rr = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);
      float d = sd_rr(p, v_rect, s_rr);
      float materialAlpha = clamp(0.5 - d * u_scale, 0.0, 1.0);
      if (materialAlpha < 0.005) discard;
      float halfMinor = max(min(v_rect.z, v_rect.w) * 0.5, 1.0);
      float inward = max(-d, 0.0);
      float rawBevel = max(v_c2.y, 0.0);
      float rawAmount = max(v_c2.z, 0.0);
      float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));
      float bevel = rawBevel * lensScale;
      float amount = rawAmount * lensScale;
      vec2 disp = vec2(0.0, 0.0);
      if (inward < bevel && bevel > 0.001 && amount > 0.001) {
        float e = 0.5;
        vec2 grad = vec2(
          sd_rr(p + vec2(e, 0.0), v_rect, s_rr) - sd_rr(p - vec2(e, 0.0), v_rect, s_rr),
          sd_rr(p + vec2(0.0, e), v_rect, s_rr) - sd_rr(p - vec2(0.0, e), v_rect, s_rr)
        ) / (2.0 * e);
        float gradLen = length(grad);
        vec2 surfaceNormal = gradLen > 0.0001 ? grad / gradLen : vec2(0.0, 0.0);
        float shortening = sqrt(clamp(gradLen, 0.0, 1.0));
        float bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);
        // Sharp optical contour lenses (blur == 0, e.g. lifted tab lens icons) use a strictly monotonic quadratic
        // profile (max |dmag/dinw| = 2*amount/bevel < 1) so thin icon strokes magnify smoothly along the glass contour
        // without ever folding backwards or detaching at inward -> 0; defocused morph lenses keep the spherical curve.
        float curve = (v_p.w <= 0.05) ? (bevelX * bevelX) : (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0)));
        float mag = amount * curve * shortening;
        disp = surfaceNormal * (-mag);
      }
      vec2 uv = (p + disp) * u_map.xy + u_map.zw;
      vec4 fg = vec4(0.0);
      if (uv.x >= u_uvc.x && uv.x <= u_uvc.z && uv.y >= u_uvc.y && uv.y <= u_uvc.w) {
        fg = texture(u_bd, uv);
      }
      o = fg * (materialAlpha * col.a);
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 2 || ONE_KIND == 4 || ONE_KIND == 5 || ONE_KIND == 16
    vec2 hs = v_rect.zw * 0.5;
    vec2 c = v_rect.xy + hs;
    // worked out as near the curve as its cover, its edge or its blur reaches
    float band = 1.0 + 2.0 / u_scale + (kind == 2 ? max(v_p.w, 0.5) : max(v_p.z, 0.0));
    // (its corner by p: v_rr, each its own)
    vec2 local_q = axis_aligned && (kind == 4 || (u_blur_layer && (kind == 0 || kind == 2)))
        ? local_px / u_scale - hs : p - c;
    float rad = mb_corner_of(local_q, v_rr);
    float d = mb_sd_box(local_q, hs, rad, band);
    #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 5
    bool tail_05 = (kind == 0 || kind == 5) && v_pad.w < -0.5 && v_pad.y == 0.0 && v_pad.z == 0.0;
    vec4 s_rr0 = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);
    if (tail_05) {
      d = sd_bubble_shape(p, v_rect, s_rr0, v_pad.w);
    } else if ((kind == 0 && v_pad.w >= 0.0) || kind == 5) {
      d = notch_cut(d, p, v_rect, v_pad);
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 4
    if (kind == 4) {
      vec2 uv = v_c2.xy + clamp(axis_aligned ? local_px / size_px : (p - v_rect.xy) / v_rect.zw, 0.0, 1.0) * v_c2.zw;
      vec2 dudx = (axis_aligned ? dFdx(vec2(gl_FragCoord.x, u_top - gl_FragCoord.y)) / max(size_px, 1e-6) : dFdx(p) / max(v_rect.zw, 1e-6)) * v_c2.zw;
      vec2 dudy = (axis_aligned ? dFdy(vec2(gl_FragCoord.x, u_top - gl_FragCoord.y)) / max(size_px, 1e-6) : dFdy(p) / max(v_rect.zw, 1e-6)) * v_c2.zw;
      vec4 pic = mb_sample_pic(clamp(uv, 0.0, 1.0), dudx, dudy);
      if (v_pad.z >= -0.5) pic = mb_convert_ext_tex(pic, u_gamut);
      float edge = clamp(0.5 - d * u_scale, 0.0, 1.0);
      if (v_pad.z > 0.5) {
        // Only picture edges inside the frame cut it; the frame's clip covers shared edges once.
        vec2 size = v_rect.zw / v_c2.zw, lo = v_rect.xy - v_c2.xy * size, hi = lo + size;
        vec2 a = lo - p, b = p - hi;
        if (axis_aligned) { a = -v_c2.xy * size - local_px / u_scale; b = local_px / u_scale - (1.0 - v_c2.xy) * size; }
        if (v_c2.x >= 0.0) a.x = -1e9; if (v_c2.y >= 0.0) a.y = -1e9;
        if (v_c2.x + v_c2.z <= 1.0) b.x = -1e9; if (v_c2.y + v_c2.w <= 1.0) b.y = -1e9;
        vec2 q = max(a, b);
        float pd = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
        pic *= v_pad.w * clamp(0.5 - pd * u_scale, 0.0, 1.0);
        pic += vec4(col.rgb * v_pad.y, v_pad.y) * (1.0 - pic.a);
        if (v_pad.x < 0.5 && max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) <= 0.0 &&
            max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w)) > 0.0 &&
            (axis_aligned
                // (in pixels as its rect_px, the clip quantized: damage span_shift.pion span_pic_inside)
                ? all(greaterThanEqual(mb_qpx4(v_rclip, u_scale).xy, v_rot.zw)) && all(lessThanEqual(mb_qpx4(v_rclip, u_scale).zw - v_rot.zw, size_px))
                : all(greaterThanEqual(v_rclip.xy, v_rect.xy)) && all(lessThanEqual(v_rclip.zw, v_rect.xy + v_rect.zw)))) edge = 1.0;
      } else if (v_pad.z < -0.5) {
        // Template alpha-mask tint (matches pixels::tinted / SwiftUI .renderingMode(.template)).
        pic = vec4(col.rgb * pic.a, pic.a);
      } else if (v_p.z > 0.0) {
        // the edge it took in (view_host.pion picture_take_ring: p.z its width, col.rgb its colour, pad.y its alpha):
        // over it inside its box, both cut once by its one outer edge below, no a (1 - a) of it left at that edge
        float inner = clamp(0.5 - (d + v_p.z) * u_scale, 0.0, 1.0);
        vec4 bc = vec4(col.rgb, 1.0) * v_pad.y;
        pic = mix(bc + pic * (1.0 - bc.a), pic, inner);
      } else {
        pic.rgb *= col.rgb;
      }
      if (v_p.w > 0.0) pic.rgb = mix(pic.rgb, vec3(dot(pic.rgb, mb_luma_weights(u_gamut))), v_p.w);
      o = pic * (col.a * edge);
      return;
    }
    #endif
    #if ONE_KIND < 0
    if (kind == 17) {
      vec2 lp = v_ramp.xy;
      vec2 sz = max(v_p.zw, vec2(1e-6));
      vec2 lhs = sz * 0.5;
      vec2 lq = lp - lhs;
      vec4 r4 = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);
      float kband = v_pad.z > 0.0 ? v_pad.z : 1e9;
      float ld = mb_sd_box(lq, lhs, mb_corner_of(lq, r4), kband);
      float fw = max(length(vec2(dFdx(ld), dFdy(ld))), 1e-4);
      float edge = clamp(0.5 - ld / fw, 0.0, 1.0);
      vec2 uv_raw = v_c2.xy + (lp / sz) * v_c2.zw;
      vec2 uv = v_c2.xy + clamp(lp / sz, 0.0, 1.0) * v_c2.zw;
      vec2 dudx = dFdx(uv_raw);
      vec2 dudy = dFdy(uv_raw);
      vec4 pic = textureGrad(u_img, clamp(uv, 0.0, 1.0), dudx, dudy);
      pic = mb_convert_ext_tex(pic, u_gamut);
      pic.rgb *= col.rgb;
      o = pic * (col.a * edge);
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 2
    if (kind == 2) {
      bool p3_dither = (int(u_gamut + 0.5) & 1) != 0;
      // inside its box alone (c2.x below 0, CSS's inset box-shadow): what lies outside the hole its edge makes (moved
      // by c2.yz, pulled in by c2.w, its corners less c2.w) inside the box, blurred by p.w (0: a sharp edge, the
      // box's cover less the hole's, so an edge the hole shares with the box leaves nothing)
      if (v_c2.x < -0.5) {
        vec2 q = local_q - v_c2.yz;
        vec2 hh = max(hs - vec2(v_c2.w), vec2(0.0));
        float r0 = mb_corner_of(q, v_rr); float hr_abs = max(abs(r0) - v_c2.w, 0.0); float hr = r0 < 0.0 ? -hr_abs : hr_abs;
        float inb = clamp(0.5 - d * u_scale, 0.0, 1.0);
        float sa = v_p.w > 0.0 ? inb * (1.0 - mb_shadow(q, hh, hr, v_p.w))
                               : max(inb - clamp(0.5 - mb_sd_box(q, hh, hr, band) * u_scale, 0.0, 1.0), 0.0);
        float eff_a = col.a * sa;
        if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);
        o = vec4(col.rgb, 1.0) * eff_a;
        return;
      }
      if (v_pad.x <= -2.5) {
        vec4 s_rr2 = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);
        float d_sh = sd_popover_arrow(p, v_rect, s_rr2, v_pad.x);
        float sig = max(v_p.w, 0.25);
        float a = 0.5 * (1.0 - mb_erf(d_sh / (sig * 1.41421356)));
        if (v_c2.x > 0.5) {
          float db = sd_popover_arrow(p + vec2(0.0, v_c2.y), v_rect, s_rr2, v_pad.x);
          a *= clamp(0.5 + db * u_scale, 0.0, 1.0);
        }
        float eff_a = col.a * a;
        if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);
        o = vec4(col.rgb, 1.0) * eff_a;
        return;
      }
      // as Core Animation's: the shape blurred, sigma its radius (corner.sl mb_shadow)
      float a = mb_shadow(local_q, hs, rad, max(v_p.w, 0.25));
      // glass's: only outside its box (c2.y above it)
      if (v_c2.x > 0.5) {
        vec2 q = local_q + vec2(0.0, v_c2.y);
        float db = mb_sd_box(q, hs, mb_corner_of(q, v_rr), band);
        a *= clamp(0.5 + db * u_scale, 0.0, 1.0);
      }
      float eff_a = col.a * a;
      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);
      o = vec4(col.rgb, 1.0) * eff_a;
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 5 || ONE_KIND == 16
    float a = clamp(0.5 - d * u_scale, 0.0, 1.0);
    #if ONE_KIND < 0 || ONE_KIND == 16
    // Plain non-adaptive kind-0 boxes share ONE_KIND=16 on the base VS; gate the gradient path on the instance's
    // real kind in v_p.y so kind-0 instances fall through to the fill/border/hollow path below.
    if (kind == 16 && int(v_p.y + 0.5) == 16) {
      // a linear gradient (CSS's): col at its start, c2 at its end, along pad.yz through its middle, as long as its
      // corners need; mixed premultiplied, dithered as it is written to 8 bits (corner.sl mb_dither)
      vec2 gd = v_pad.yz / max(length(v_pad.yz), 1e-6);
      float gt = clamp(dot(p - c, gd) / max(abs(v_rect.z * gd.x) + abs(v_rect.w * gd.y), 1e-6) + 0.5, 0.0, 1.0);
      vec4 gf = mix(vec4(col.rgb, 1.0) * col.a, vec4(v_c2.rgb, 1.0) * v_c2.a, gt);
      gf.rgb = clamp(gf.rgb + vec3(mb_dither(p * u_scale) * gf.a / 255.0), vec3(0.0), vec3(gf.a));
      o = gf * a;
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 5
    if (kind == 5) {
      // frosted: the blurred copy, saturated, the tint over it; the rim (a hairline inside the edge, the top left lit,
      // the foot and right less), 0.5 wide
      bool prog_glass = (v_pad.z < -0.5);
      vec3 g3 = backdrop(p);
      // UIScrollEdgeEffect.soft's veil and saturation follow its mask, Core Animation's easeInEaseOut
      // (cubic-bezier(0.42, 0, 0.58, 1)) closed form within 1/255: 0.52 smoothstep + 0.48 smootherstep, to the 0.92
      float f_clamped = clamp(fade_r, 0.0, 1.0);
      float s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);
      float s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);
      float m_soft = 0.52 * s3 + 0.48 * s5;
      float soft_w = pow(max(m_soft, 0.0), 0.92);
      float ps = prog_glass ? soft_w : 1.0;
      float sat = prog_glass ? mix(1.0, v_p.z, ps) : v_p.z;
      g3 = max(mix(vec3(luma(g3)), g3, sat), 0.0);
      float ta = prog_glass ? (col.a * soft_w) : col.a;
      g3 = g3 * (1.0 - ta) + col.rgb * ta;
      if (v_c2.x + v_c2.y + v_c2.z > 0.0) {
        float edge = clamp(0.5 + (d + 0.5) * u_scale, 0.0, 1.0);
        float lit = clamp(0.5 + (tail_05 ? sd_bubble_shape(p - 0.5, v_rect, s_rr0, v_pad.w) : notch_cut(sd_rr(p - 0.5, v_rect, v_rr), p - 0.5, v_rect, v_pad)) * u_scale, 0.0, 1.0);
        float back = clamp(0.5 + (tail_05 ? sd_bubble_shape(p + 0.5, v_rect, s_rr0, v_pad.w) : notch_cut(sd_rr(p + 0.5, v_rect, v_rr), p + 0.5, v_rect, v_pad)) * u_scale, 0.0, 1.0);
        g3 = mix(g3, vec3(1.0), v_c2.x * edge);
        g3 = mix(g3, vec3(1.0), v_c2.y * lit);
        g3 = mix(g3, vec3(1.0), v_c2.z * back);
      }
      // dithered as it is written to 8 bits, so its slopes do not band (corner.sl mb_dither)
      g3 += mb_dither(p * u_scale) * ps / 255.0;
      float edge_a = prog_glass ? smoothstep(0.0, 0.04, fade_r) : 1.0;
      o = vec4(g3, 1.0) * (a * v_c2.w * edge_a);
      return;
    }
    #endif
    #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 16
    vec4 fill = vec4(col.rgb, 1.0) * col.a;
    if (v_p.z > 0.0) {
      float inner = clamp(0.5 - (d + v_p.z) * u_scale, 0.0, 1.0);
      if (v_c2.a < 0.0) {
        float ra = min(-v_c2.a, 1.0);
        float denom = 1.0 - a * (1.0 - inner) * cover * ra;
        o = (col.a > 0.0 && denom > 1e-4 && cover > 1e-4) ? fill * min((a * inner) / denom, 1.0 / cover) : vec4(0.0);
        return;
      }
      vec4 bc = vec4(v_c2.rgb, 1.0) * v_c2.a;
      fill = mix(bc, fill, inner);
    }
    o = fill * a;
    #endif
    #endif
    #endif
  }
  #if (ONE_KIND < 0 || ONE_KIND == 4) && !defined(MB_PLAIN_CLIP) && !defined(MB_ROUND_CLIP)
  float reveal_cover(vec2 cp, vec2 at_p, vec2 fpx, bool px_clip) {
    vec4 oq = mb_qpx4(v_oclip, u_scale);
    vec2 from_c = px_clip ? (fpx - 0.5 * (oq.xy + oq.zw)) / u_scale : cp - 0.5 * (v_oclip.xy + v_oclip.zw);
    float core_r = -v_orc.x;
    float band_w = max(core_r * (-v_ors.x), 1.0 / u_scale);
    float t = clamp((length(from_c) - core_r) / band_w, 0.0, 1.0);
    float cov = t * t * (3.0 - 2.0 * t);
    if (t > 0.0 && t < 1.0) {
      vec2 px = at_p * u_scale;
      float guard = min(2.0 * min(cov, 1.0 - cov), 2.0 / 255.0);
      cov += mb_dither(px + floor(px.yx * 0.5)) * guard;
    }
    return cov;
  }
  #endif
  // cut to its square, hard; then to its rounded rects, covered as edges are
  void main() {
    v_p = v_packed;
    float fade_mask = floor(v_packed.y / 32.0);
    v_p.y -= fade_mask * 32.0;
    vec2 sm0 = unpackSnorm2x16(v_rs_ors.x), sm1 = unpackSnorm2x16(v_rs_ors.y);
    vec2 sm2 = unpackSnorm2x16(v_rs_ors.z), sm3 = unpackSnorm2x16(v_rs_ors.w);
    v_rs = vec4(sm0.x, sm1.x, sm2.x, sm3.x);
    v_ors = vec4(sm0.y, sm1.y, sm2.y, sm3.y);
    vec2 at_p = vec2(gl_FragCoord.x, u_top - gl_FragCoord.y) / u_scale + u_origin;
    vec2 p = at_p, cp = at_p;
    float rl = dot(v_rot.xy, v_rot.xy);
    if (rl > 0.5) {
      vec2 cs = rl > 2.0 ? v_rot.xy * 0.5 : v_rot.xy;
      vec2 d = at_p - v_rot.zw;
      p = v_rot.zw + vec2(cs.x * d.x + cs.y * d.y, -cs.y * d.x + cs.x * d.y);
      cp = rl > 2.0 ? at_p : p;
    }
    float cover = 1.0;
    // cut to its square, hard; then to its rounded rects, covered as edges are: where cp is the pixel itself, in pixels
    // against the clips' edges quantized (mb_qpx), so a pixel moved whole pixels with them is cut and covered the same
    bool px_clip = rl <= 0.5 || rl > 2.0;
    vec2 fpx = vec2(gl_FragCoord.x, u_top - gl_FragCoord.y) + u_origin * u_scale;
    vec2 lp;
    if (px_clip) {
      vec4 cq = mb_qpx4(v_clip, u_scale);
      if (fpx.x < cq.x || fpx.y < cq.y || fpx.x > cq.z || fpx.y > cq.w) discard;
    } else if (cp.x < v_clip.x || cp.y < v_clip.y || cp.x > v_clip.z || cp.y > v_clip.w) discard;
  #ifdef MB_PLAIN_CLIP
    bool rounded = max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w)) > 0.0;
    // The VS may have cleared all four radii. Where one remains, even a straight side has coverage.
    if (rounded) {
      vec4 lc = mb_clip_at(v_rclip, cp, fpx, px_clip, lp);
      float d = mb_sd_clip(lp, lc, vec4(0.0), vec4(0.0), 1.0 + 2.0 / u_scale);
      cover = clamp(0.5 - d * u_scale, 0.0, 1.0);
      if (cover <= 0.0) discard;
    }
  #elif defined(MB_COMPACT) && !defined(MB_ROUND_CLIP)
    for (int i = 0; i < 2; ++i) {
      bool inner = i == 0;
      vec4 r = inner ? v_rc : v_orc;
      bool positive = max(max(r.x, r.y), max(r.z, r.w)) > 0.0;
      bool exclude = !inner && !positive && min(min(r.x, r.y), min(r.z, r.w)) < 0.0;
      #if ONE_KIND < 0 || ONE_KIND == 4
      if (exclude && v_ors.x < 0.0 && v_ors.x > -0.5) {
        cover *= reveal_cover(cp, at_p, fpx, px_clip);
        if (cover <= 0.0) discard;
      } else
      #endif
      if (positive || exclude) {
        vec4 lc = mb_clip_at(inner ? v_rclip : v_oclip, cp, fpx, px_clip, lp);
        float a = clip_cover(lp, lc, positive ? r : -r, inner ? v_rs : v_ors, u_scale);
        cover *= exclude ? (1.0 - a) : a;
        if (cover <= 0.0) discard;
      }
    }
  #else
    if (max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w)) > 0.0) {
      vec4 lc = mb_clip_at(v_rclip, cp, fpx, px_clip, lp);
    #ifdef MB_ROUND_CLIP
      cover = clip_cover(lp, lc, v_rc, vec4(0.0), u_scale);
    #else
      cover = clip_cover(lp, lc, v_rc, v_rs, u_scale);
    #endif
      if (cover <= 0.0) discard;
    }
    #ifndef MB_ROUND_CLIP
    // and by the clip outside it, where it has one (positive orc: intersection; negative orc: rounded exclusion)
    bool orc_pos = max(max(v_orc.x, v_orc.y), max(v_orc.z, v_orc.w)) > 0.0;
    bool orc_neg = !orc_pos && min(min(v_orc.x, v_orc.y), min(v_orc.z, v_orc.w)) < 0.0;
    #if ONE_KIND < 0 || ONE_KIND == 4
    if (orc_neg && v_ors.x < 0.0 && v_ors.x > -0.5) {
      cover *= reveal_cover(cp, at_p, fpx, px_clip);
      if (cover <= 0.0) discard;
    } else
    #endif
    if (orc_pos || orc_neg) {
      vec4 olc = mb_clip_at(v_oclip, cp, fpx, px_clip, lp);
      float oc = clip_cover(lp, olc, orc_pos ? v_orc : -v_orc, v_ors, u_scale);
      cover *= orc_pos ? oc : (1.0 - oc);
      if (cover <= 0.0) discard;
    }
    #endif
  #endif
    // and faded out towards a cut, each pixel by where it is (scene.pion 52-59)
    int kind = (MB_SINGLE_LIQUID != 0) ? 6 : (ONE_KIND >= 0 ? ONE_KIND : int(v_p.y + 0.5));
    bool prog_glass = (kind == 5 && v_pad.z < -0.5);
    float fade_r = 1.0;
    if (kind != 17) {
      vec4 ramp = clamp(v_ramp, 0.0, 1.0);
      bvec4 eased = notEqual(ivec4(int(fade_mask)) & ivec4(1, 2, 4, 8), ivec4(0));
      bool in_smooth = false;
      if (!prog_glass && any(eased)) {
        // A zero ramp discards below. Ignore completed smooth edges beside a linear ramp.
        in_smooth = any(lessThan(mix(vec4(1.0), ramp, eased), vec4(1.0)));
        // 1 - u^3 (4 - 3u), u = 1 - t: flat to C2 where it leaves whole, steepest at t = 1/3, flat (C1) at the cut
        vec4 rq = 1.0 - ramp;
        ramp = mix(ramp, 1.0 - rq * rq * rq * (4.0 - 3.0 * rq), eased);
      }
      fade_r = ramp.x * ramp.y * ramp.z * ramp.w;
      if (fade_r <= 0.0) discard;
  #if ONE_KIND < 0 || ONE_KIND == 0 || ONE_KIND == 4 || ONE_KIND == 16
      // Plain boxes share ONE_KIND=16 with gradients. Check the actual instance: boxes and pictures, not gradients.
      // Cross the Bayer phases so each 16px row and column has zero mean in window pixels.
      int dk = int(v_p.y + 0.5);
      if (in_smooth && (dk == 0 || dk == 4)) {
        vec2 px = at_p * u_scale;
        float guard = min(2.0 * min(fade_r, 1.0 - fade_r), 2.0 / 255.0);
        fade_r += mb_dither(px + floor(px.yx * 0.5)) * guard;
      }
  #endif
      if (!prog_glass) {
        cover *= fade_r;
        if (cover <= 0.0) discard;
      }
    }
    shade(p, fade_r, cover);
    o *= cover;
  }`;
  // the flat pipeline: a ground's colour where it is covered whole, cut by straight clips alone (bands.h mb_pieces)
  const FS_FLAT = `#version 300 es
  precision highp float;
  precision highp int;
  flat in vec4 v_color;
  out vec4 o;
  void main() { o = vec4(v_color.rgb, 1.0) * v_color.a; }`;
  // fast path for simple axis-aligned, sharp-cornered, borderless rectangles (same AA as FS)
  const FS_RECT = `#version 300 es
  precision highp float;
  precision highp int;
  flat in vec4 v_rot;
  flat in vec4 v_rect;
  flat in vec4 v_color;
  flat in vec4 v_clip;
  uniform float u_scale;
  uniform float u_top;
  uniform bool u_blur_layer;
  uniform float u_gamut;
  uniform vec2 u_origin;
  out vec4 o;
  // A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,
  // it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s
  // where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).
  highp float mb_qpx(highp float c, highp float s) {
    highp float p = c * s;
    if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;
    return floor(p * 64.0 + 0.5) / 64.0;
  }
  void main() {
    vec2 fp = vec2(gl_FragCoord.x, u_top - gl_FragCoord.y);
    vec2 p = fp / u_scale;
    vec4 cq = vec4(mb_qpx(v_clip.x, u_scale), mb_qpx(v_clip.y, u_scale), mb_qpx(v_clip.z, u_scale), mb_qpx(v_clip.w, u_scale));
    if (fp.x < cq.x || fp.y < cq.y || fp.x > cq.z || fp.y > cq.w) discard;
    vec2 hs = v_rect.zw * 0.5;
    vec2 q = abs(u_blur_layer ? (vec2(gl_FragCoord.x, u_top - gl_FragCoord.y) - v_rot.zw) / u_scale - hs : p - (v_rect.xy + hs)) - hs;
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
    o = (vec4(v_color.rgb, 1.0) * v_color.a) * clamp(0.5 - d * u_scale, 0.0, 1.0);
  }`;
  // glass's passes over its copy of what is under it
  const PVS = `#version 300 es
  void main() {
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
  }`;
  const PFS = `#version 300 es
  #ifndef POST_MODE
  #define POST_MODE 0
  #endif
  precision highp float;
  precision highp int;
  #if POST_MODE == 0 || POST_MODE == 3
  ${CORNERS}
  ${CONTAINED_GLSL}
  #endif
  // The backdrop's passes: u_a.xy the source's texel, u_a.z 1 halving (dual Kawase's down), 2 a Gaussian along u_b.zw
  // of deviation u_a.w (texels), 7 that Gaussian both ways at once, 8 two halvings at once; u_b.xy the last texel's
  // centre of what the source holds
  uniform highp sampler2D u_src;
  #if POST_MODE == 0 || POST_MODE == 4
  uniform highp sampler2D u_lv1;
  uniform highp sampler2D u_lv2;
  #endif
  #if POST_MODE == 0 || POST_MODE == 4 || POST_MODE == 5
  uniform highp sampler2D u_lv3;
  #endif
  uniform vec4 u_a;
  uniform vec4 u_b;
  #if POST_MODE == 0 || POST_MODE == 3 || POST_MODE == 4 || POST_MODE == 5 || POST_MODE == 7
  uniform vec4 u_c[9];
  #endif
  out vec4 o;
  #if POST_MODE == 0 || POST_MODE == 4
  // Explicit taps avoid array constructors rejected by some Mali GLSL ES compilers.
  vec4 mb_prog_row(vec4 ux, float y, float p1, float p2) {
    return texture(u_src, vec2(ux.x, y)) * p2
         + texture(u_src, vec2(ux.y, y)) * p1
         + texture(u_src, vec2(ux.z, y)) * p1
         + texture(u_src, vec2(ux.w, y)) * p2;
  }
  // A progressive blur's look at deviation target_px (whole-size pixels) from its levels: u_src whole size, u_lv1..3
  // each Gaussian to sp^(j/k); under lv1's an exact 3x3 / 7x7 Gaussian of u_src going over to lv1, above it between
  // the levels by the log of the deviation, at sp or more the top level itself
  vec4 mb_prog_pyr(vec2 fc, vec4 m0, vec4 m1, vec4 m2, vec4 m3, float sp, float kf, float target_px) {
    int ki = int(kf + 0.5);
    if (target_px >= sp) {
      if (ki <= 1) return texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw));
      if (ki == 2) return texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw));
      return texture(u_lv3, clamp(fc * m3.xy, m3.xy * 4.0, m3.zw));
    }
    float sig1 = pow(sp, 1.0 / kf);
    if (target_px <= sig1 || kf <= 1.05) {
      vec2 uv0_min = m0.xy * 0.5, uv0_max = m0.zw;
      vec2 c_uv = fc * m0.xy;
      vec4 g_small;
      if (target_px <= 0.01) {
        g_small = texture(u_src, clamp(c_uv, uv0_min, uv0_max));
      } else if (target_px <= 0.55) {
        // Exact separable 3x3 Gaussian via 2x2 bilinear taps (center weight 0.5 split across +-o1)
        float inv2 = -0.5 / (target_px * target_px);
        float w1 = exp(inv2);
        float o1 = w1 / (0.5 + w1);
        vec2 ox = vec2(o1, 0.0) * m0.xy;
        vec2 oy = vec2(0.0, o1) * m0.xy;
        g_small = (texture(u_src, clamp(c_uv - ox - oy, uv0_min, uv0_max)) +
                   texture(u_src, clamp(c_uv + ox - oy, uv0_min, uv0_max)) +
                   texture(u_src, clamp(c_uv - ox + oy, uv0_min, uv0_max)) +
                   texture(u_src, clamp(c_uv + ox + oy, uv0_min, uv0_max))) * 0.25;
      } else {
        // Exact separable 7x7 Gaussian via 4x4 bilinear taps (zero gaps, zero comb ghosting)
        float inv2 = -0.5 / (target_px * target_px);
        float w1 = exp(inv2);
        float w2 = exp(4.0 * inv2);
        float w3 = exp(9.0 * inv2);
        float W1 = 0.5 + w1;
        float W2 = w2 + w3;
        float o1 = w1 / W1;
        float o2 = (2.0 * w2 + 3.0 * w3) / max(W2, 1e-6);
        float inv_sum = 0.5 / (W1 + W2);
        float p1 = W1 * inv_sum;
        float p2 = W2 * inv_sum;
        vec4 offsets = vec4(-o2, -o1, o1, o2);
        vec4 ux = clamp(vec4(c_uv.x) + offsets * m0.x, uv0_min.x, uv0_max.x);
        vec4 uy = clamp(vec4(c_uv.y) + offsets * m0.y, uv0_min.y, uv0_max.y);
        g_small = mb_prog_row(ux, uy.x, p1, p2) * p2
                + mb_prog_row(ux, uy.y, p1, p2) * p1
                + mb_prog_row(ux, uy.z, p1, p2) * p1
                + mb_prog_row(ux, uy.w, p1, p2) * p2;
      }
      float blend_lo = min(1.1, sig1 * 0.45);
      float bt = clamp((target_px - blend_lo) / max(sig1 - blend_lo, 1e-4), 0.0, 1.0);
      float blend1 = bt > 0.0 ? pow(bt, 1.8) : 0.0;
      if (blend1 > 0.0) return mix(g_small, texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw)), blend1);
      return g_small;
    }
    // three levels (k 3): lv2 at the soft core, 3.25 of 32 (mb_prog_level_px), between lv1 and lv3 by the log of the
    // deviation, so a core of lv2 is a level itself, never lv1 mixed in
    if (kf > 2.5) {
      float sig2 = min(pow(sp, 2.0 / 3.0), max(sig1 * 1.35, sp * 0.1015625));
      if (target_px <= sig2) {
        return mix(texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw)), texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw)), clamp(log(target_px / sig1) / max(log(sig2 / sig1), 1e-4), 0.0, 1.0));
      }
      return mix(texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw)), texture(u_lv3, clamp(fc * m3.xy, m3.xy * 4.0, m3.zw)), clamp(log(target_px / sig2) / max(log(sp / sig2), 1e-4), 0.0, 1.0));
    }
    float lv_u = clamp(1.0 + (kf - 1.0) * log(target_px / sig1) / max(log(sp / sig1), 1e-4), 1.0, kf);
    int idx = min(int(floor(lv_u)), ki - 1);
    if (idx < 0) idx = 0;
    float f = lv_u - float(idx);
    vec4 c0, c1;
    if (idx == 0) {
      c0 = texture(u_src, clamp(fc * m0.xy, m0.xy * 0.5, m0.zw));
      c1 = texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw));
    } else if (idx == 1) {
      c0 = texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw));
      c1 = texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw));
    } else {
      c0 = texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw));
      c1 = texture(u_lv3, clamp(fc * m3.xy, m3.xy * 4.0, m3.zw));
    }
    return mix(c0, c1, f);
  }
  #endif
  void main() {
    vec2 ts = u_a.xy;
    vec2 lo = ts * 0.5, hi = u_b.xy;
    #if POST_MODE == 0 || POST_MODE == 8
    if (POST_MODE == 8 || u_a.z > 7.5) {
      // Two halvings at once, for a level a wide Gaussian follows: their kernel (8 texels each way, variance 3.75
      // texels) as 4 x 4 bilinear looks, the two nearest texels each way one look, the next two the other, the look
      // placed for the same variance
      vec2 off = u_b.zw;
      vec2 lo8 = off + lo;
      vec2 c = floor(gl_FragCoord.xy) * 4.0 + 2.0;
      vec4 o4 = vec4(-3.0333333, -0.9545454, 0.9545454, 3.0333333);
      vec4 w4 = vec4(0.15625, 0.34375, 0.34375, 0.15625);
      vec4 acc = vec4(0.0);
      for (int iy = 0; iy < 4; iy++) {
        float uy = clamp(off.y + (c.y + o4[iy]) * ts.y, lo8.y, hi.y);
        vec4 row = texture(u_src, vec2(clamp(off.x + (c.x + o4.x) * ts.x, lo8.x, hi.x), uy)) * w4.x +
                   texture(u_src, vec2(clamp(off.x + (c.x + o4.y) * ts.x, lo8.x, hi.x), uy)) * w4.y +
                   texture(u_src, vec2(clamp(off.x + (c.x + o4.z) * ts.x, lo8.x, hi.x), uy)) * w4.z +
                   texture(u_src, vec2(clamp(off.x + (c.x + o4.w) * ts.x, lo8.x, hi.x), uy)) * w4.w;
        acc += row * w4[iy];
      }
      o = acc;
      return;
    }
    #endif
    #if POST_MODE == 0 || POST_MODE == 7
    if (POST_MODE == 7 || u_a.z > 6.5) {
      // A Gaussian both ways at once, its looks worked out by the host (blur2dLooks): u_c[4].x of them each way at
      // offsets and weights u_c[0..3] ((offset, weight) pairs, the centre's first: mirrored but for it); u_c[4].y 1:
      // 4 looks each way at u_c[0] offsets, u_c[1] weights, none mirrored
      vec2 uv = gl_FragCoord.xy * ts;
      int m = int(u_c[4].x + 0.5);
      bool flat4 = u_c[4].y > 0.5;
      int taps = flat4 ? 4 : 2 * m - 1;
      vec4 acc = vec4(0.0);
      float wsum = 0.0;
      for (int b = 0; b < 13; b++) {
        if (b >= taps) break;
        int bi = flat4 ? b : (b + 1) / 2;
        vec4 pb = u_c[bi / 2];
        float oy = flat4 ? u_c[0][b] : ((bi & 1) == 0 ? pb.x : pb.z);
        float wy = flat4 ? u_c[1][b] : ((bi & 1) == 0 ? pb.y : pb.w);
        if (!flat4 && (b & 1) == 0 && b > 0) oy = -oy;
        vec4 row = vec4(0.0);
        float rs = 0.0;
        for (int a = 0; a < 13; a++) {
          if (a >= taps) break;
          int ai = flat4 ? a : (a + 1) / 2;
          vec4 pa = u_c[ai / 2];
          float ox = flat4 ? u_c[0][a] : ((ai & 1) == 0 ? pa.x : pa.z);
          float wx = flat4 ? u_c[1][a] : ((ai & 1) == 0 ? pa.y : pa.w);
          if (!flat4 && (a & 1) == 0 && a > 0) ox = -ox;
          row += texture(u_src, clamp(uv + vec2(ox, oy) * ts, lo, hi)) * wx;
          rs += wx;
        }
        acc += row / rs * wy;
        wsum += wy;
      }
      o = acc / wsum;
      return;
    }
    #endif
    #if POST_MODE == 0 || POST_MODE == 6
    if (POST_MODE == 6 || u_a.z > 5.5) {
      vec2 uv = gl_FragCoord.xy * ts;
      vec2 dir = u_b.zw * ts;
      float sg = u_a.w;
      float k = -0.5 / (sg * sg);
      vec4 c0 = texture(u_src, clamp(uv, lo, hi));
      vec4 oS = c0;
      vec3 oL = pow(max(c0.rgb, vec3(0.0)), vec3(2.2));
      float wsum = 1.0;
      int n = int(ceil(sg * 3.0));
      for (int i = 1; i <= 64; i += 2) {
        if (i > n) break;
        float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);
        float w = w1 + w2;
        float off = (float(i) * w1 + float(i + 1) * w2) / w;
        vec4 cp = texture(u_src, clamp(uv + dir * off, lo, hi));
        vec4 cm = texture(u_src, clamp(uv - dir * off, lo, hi));
        oS += (cp + cm) * w;
        oL += (pow(max(cp.rgb, vec3(0.0)), vec3(2.2)) + pow(max(cm.rgb, vec3(0.0)), vec3(2.2))) * w;
        wsum += 2.0 * w;
      }
      vec4 outS = oS / wsum;
      // Separable H+V bright-gated linear-light wide blur: exact for axis-aligned features, mildly directional on diagonals.
      vec3 outL = pow(max(oL / wsum, vec3(0.0)), vec3(1.0 / 2.2));
      float bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);
      o = vec4(mix(outS.rgb, outL, bw), outS.a);
      return;
    }
    #endif
    #if POST_MODE == 0 || POST_MODE == 5
    if (POST_MODE == 5 || u_a.z > 4.5) {
      vec4 cSharp;
      float sg = u_a.w;
      if (sg > 0.3) {
        vec2 uv = gl_FragCoord.xy * ts;
        vec2 dir = u_b.zw * ts;
        float k = -0.5 / (sg * sg);
        vec4 o_sum = texture(u_src, clamp(uv, lo, hi));
        float wsum = 1.0;
        int n = int(ceil(sg * 3.0));
        for (int i = 1; i <= 64; i += 2) {
          if (i > n) break;
          float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);
          float w = w1 + w2;
          float off = (float(i) * w1 + float(i + 1) * w2) / w;
          o_sum += (texture(u_src, clamp(uv + dir * off, lo, hi)) + texture(u_src, clamp(uv - dir * off, lo, hi))) * w;
          wsum += 2.0 * w;
        }
        cSharp = o_sum / wsum;
      } else if (u_c[4].w > 0.001) {
        vec2 uv = gl_FragCoord.xy * ts;
        vec2 ox = vec2(u_c[4].w, 0.0) * ts;
        vec2 oy = vec2(0.0, u_c[4].w) * ts;
        cSharp = (texture(u_src, clamp(uv - ox - oy, lo, hi)) +
                  texture(u_src, clamp(uv + ox - oy, lo, hi)) +
                  texture(u_src, clamp(uv - ox + oy, lo, hi)) +
                  texture(u_src, clamp(uv + ox + oy, lo, hi))) * 0.25;
      } else {
        cSharp = texture(u_src, clamp(gl_FragCoord.xy * ts, lo, hi));
      }
      vec4 cWide = texture(u_lv3, clamp(gl_FragCoord.xy * u_c[5].xy, u_c[5].zw * 0.5, u_c[4].xy));
      o = mix(cWide, cSharp, u_c[4].z);
      return;
    }
    #endif
    #if POST_MODE == 0 || POST_MODE == 4
    if (POST_MODE == 4 || u_a.z > 3.5) {
      vec2 p = u_c[0].xy + gl_FragCoord.xy * u_c[0].zw;
      float ramp = 1.0;
      if (u_c[1].y != 0.0) ramp *= clamp((p.y - u_c[1].x) / abs(u_c[1].y), 0.0, 1.0);
      if (u_c[1].w != 0.0) ramp *= clamp((u_c[1].z - p.y) / abs(u_c[1].w), 0.0, 1.0);
      if (u_c[2].y != 0.0) ramp *= clamp((p.x - u_c[2].x) / abs(u_c[2].y), 0.0, 1.0);
      if (u_c[2].w != 0.0) ramp *= clamp((u_c[2].z - p.x) / abs(u_c[2].w), 0.0, 1.0);
      float sp = max(u_c[3].x, 1.0);
      float kf = u_c[3].y;
      vec4 m0 = u_c[4], m1 = u_c[5], m2 = u_c[6], m3 = u_c[7];
      if (kf < 0.5) { o = texture(u_src, clamp(gl_FragCoord.xy * m0.xy, m0.xy * 0.5, m0.zw)); return; }
      float r = clamp(ramp, 0.0, 1.0);
      if (r <= 0.0) { o = texture(u_src, clamp(gl_FragCoord.xy * m0.xy, m0.xy * 0.5, m0.zw)); return; }
      // UIScrollEdgeEffect.soft: the mask m, easeInEaseOut (0.52 smoothstep + 0.48 smootherstep, within 1/255), drives
      // two Gaussians from the same levels, a core of 3.25/32 of the deviation (lv2 whole) under the whole deviation (lv3;
      // with fewer levels sp sqrt(m)), the halo 0.60 m of it; whole (r 1) the core still shows: no seam where the ramp tops out
      float s3 = r * r * (3.0 - 2.0 * r);
      float s5 = r * r * r * (r * (r * 6.0 - 15.0) + 10.0);
      float m = 0.52 * s3 + 0.48 * s5;
      float core_px = sp * 0.1015625 * m;
      float w_halo = 0.60 * m;
      vec4 c_core = mb_prog_pyr(gl_FragCoord.xy, m0, m1, m2, m3, sp, kf, core_px);
      vec4 c_halo = kf > 2.5 ? texture(u_lv3, clamp(gl_FragCoord.xy * m3.xy, m3.xy * 4.0, m3.zw)) : mb_prog_pyr(gl_FragCoord.xy, m0, m1, m2, m3, sp, kf, sp * sqrt(m));
      o = mix(c_core, c_halo, w_halo);
      return;
    }
    #endif
    #if POST_MODE == 0 || POST_MODE == 3
    if (POST_MODE == 3 || u_a.z > 2.5) {
      vec2 p = u_c[0].xy + gl_FragCoord.xy * u_c[0].zw;
      p = mb_contained_point(p, u_c[1], u_c[2], u_c[3], u_c[4], u_c[5], u_c[6], u_c[7], u_c[8], u_c[0].z);
      o = texture(u_src, clamp((p - u_c[0].xy) / u_c[0].zw * ts, lo, hi));
      return;
    }
    #endif
    #if POST_MODE == 0 || POST_MODE == 1
    if (POST_MODE == 1 || u_a.z < 1.5) {
      vec2 off = u_b.zw;
      vec2 lo1 = off + lo;
      vec2 uv = off + gl_FragCoord.xy * 2.0 * ts;
      vec4 s = texture(u_src, clamp(uv, lo1, hi)) * 4.0;
      s += texture(u_src, clamp(uv - ts, lo1, hi));
      s += texture(u_src, clamp(uv + ts, lo1, hi));
      s += texture(u_src, clamp(uv + vec2(ts.x, -ts.y), lo1, hi));
      s += texture(u_src, clamp(uv + vec2(-ts.x, ts.y), lo1, hi));
      o = s / 8.0;
      return;
    }
    #endif
    #if POST_MODE == 0 || POST_MODE == 2
    vec2 uv = gl_FragCoord.xy * ts;
    vec2 dir = u_b.zw * ts;
    float sg = u_a.w;
    float k = -0.5 / (sg * sg);
    vec4 s = texture(u_src, clamp(uv, lo, hi));
    float wsum = 1.0;
    int n = int(ceil(sg * 3.0));
    for (int i = 1; i <= 64; i += 2) {
      if (i > n) break;
      float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);
      float w = w1 + w2;
      float off = (float(i) * w1 + float(i + 1) * w2) / w;
      s += (texture(u_src, clamp(uv + dir * off, lo, hi)) + texture(u_src, clamp(uv - dir * off, lo, hi))) * w;
      wsum += 2.0 * w;
    }
    o = s / wsum;
    #endif
  }`;

  const AD_PEAK_FS = `#version 300 es
  precision highp float;
  precision highp int;
  uniform highp sampler2D u_bd;
  uniform vec4 u_map;
  uniform vec4 u_uvc;
  uniform vec4 u_box;
  out vec4 o;
  float mb_ink_luma(vec3 c) { return dot(c * c, vec3(0.2126, 0.7152, 0.0722)); }
  void main() {
    int lx = int(gl_FragCoord.x);
    vec2 c = u_box.xy, h = u_box.zw;
    float peak = 0.0;
    if (u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {
      float rx = max(h.x - 4.0, 0.0);
      float ry = max(h.y - 4.0, 0.0);
      int nx = rx > 0.0 ? int(clamp(ceil(rx / 8.0), 1.0, 64.0)) : 0;
      int ny = ry > 0.0 ? int(clamp(ceil(ry / 8.0), 1.0, 8.0)) : 0;
      float sx = nx > 0 ? rx / float(nx) : 0.0;
      float sy = ny > 0 ? ry / float(ny) : 0.0;
      for (int iy = 0; iy <= 16; iy++) {
        if (iy > ny * 2) break;
        float py = c.y + float(iy - ny) * sy;
        for (int ix = lx; ix <= 128; ix += 32) {
          if (ix > nx * 2) break;
          float px = c.x + float(ix - nx) * sx;
          vec2 guv = vec2(px, py) * u_map.xy + u_map.zw;
          if (guv.x >= u_uvc.x && guv.x <= u_uvc.z && guv.y >= u_uvc.y && guv.y <= u_uvc.w) {
            float y = mb_ink_luma(clamp(texture(u_bd, guv).rgb, 0.0, 1.0));
            if (y > peak) {
              peak = y;
              if (peak >= 0.08) break;
            }
          }
        }
        if (peak >= 0.08) break;
      }
    }
    o = vec4(clamp(peak, 0.0, 1.0), 0.0, 0.0, 1.0);
  }`;

  const AD_FS = `#version 300 es
  precision highp float;
  precision highp int;
  uniform highp sampler2D u_bd;
  uniform highp sampler2D u_prev;
  uniform highp sampler2D u_peak;
  uniform vec4 u_map;
  uniform vec4 u_uvc;
  uniform vec4 u_box;
  uniform vec4 u_param;
  out vec4 o;
  float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
  float mb_ink_luma(vec3 c) { return dot(c * c, vec3(0.2126, 0.7152, 0.0722)); }
  float mb_unpack16(vec2 rg) {
    float hi = floor(clamp(rg.x, 0.0, 1.0) * 255.0 + 0.5);
    float lo = floor(clamp(rg.y, 0.0, 1.0) * 255.0 + 0.5);
    return (hi * 256.0 + lo) / 65535.0;
  }
  vec2 mb_pack16(float v) {
    float q = floor(clamp(v, 0.0, 1.0) * 65535.0 + 0.5);
    float hi = floor(q / 256.0);
    float lo = q - hi * 256.0;
    return vec2(hi / 255.0, lo / 255.0);
  }
  void main() {
    float is_dark = u_param.x;
    bool is_inverting = u_param.y > 3.5;
    float p1 = u_param.y - (is_inverting ? 4.0 : 0.0);
    bool is_through = p1 > 1.5;
    float is_new = p1 - (is_through ? 2.0 : 0.0);
    float dt = u_param.z;
    float hole_y = (is_dark > 0.5) ? 0.0 : 1.0;
    vec2 c = u_box.xy, h = u_box.zw;
    float sum = 0.0, mx1 = -1.0, mx2 = -1.0, mn1 = 2.0, mn2 = 2.0;
    for (int iy = -1; iy <= 1; iy++) {
      float py = c.y + float(iy) * (h.y * 0.60);
      for (int ix = -2; ix <= 2; ix++) {
        float px = c.x + float(ix) * (h.x * 0.38);
        vec2 uv = clamp(vec2(px, py) * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw);
        vec4 smp = texture(u_bd, uv);
        float a = is_through ? clamp(smp.a, 0.0, 1.0) : 1.0;
        float y = mb_ink_luma(clamp(smp.rgb + vec3((1.0 - a) * hole_y), 0.0, 1.0));
        sum += y;
        if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }
        if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }
      }
    }
    float bgL = (sum - mx1 - mx2 - mn1 - mn2) / 11.0;
    int sid = int(u_param.w + 0.5);
    vec4 prev = texelFetch(u_prev, ivec2(sid, 0), 0);
    float prevT = mb_unpack16(prev.rg);
    float latch, target;
    float slot_tint_a = (is_dark > 0.5) ? max(is_dark - (is_dark > 1.5 ? 2.0 : 1.0), 0.0) : max(-is_dark, 0.0);
    if (is_dark > 0.5) {
      float baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));
      float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
      target = smoothstep(0.08, 0.42, bgL) * (1.0 - extra);
      latch = 64.0 / 255.0;
    } else {
      float baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));
      float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
      float c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));
      float effBgL = c_eq * c_eq;
      float q = floor(extra * 46.0 + 0.5);
      if (is_inverting) {
        int pcode = int(floor(clamp(prev.b, 0.0, 1.0) * 255.0 + 0.5));
        bool prev_dark = (is_new <= 0.5) && (pcode > 208);
        bool on = prev_dark ? (effBgL <= 0.21) : (effBgL < 0.14);
        target = on ? 1.0 : 0.0;
        latch = on ? ((255.0 - q) / 255.0) : ((160.0 + q) / 255.0);
      } else {
        target = (1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra);
        latch = q / 255.0;
      }
    }
    float nextT;
    if (is_new > 0.5 || dt >= 1.0 || slot_tint_a >= 0.88) nextT = target;
    else if (dt <= 0.0) nextT = prevT;
    else {
      nextT = mix(prevT, target, 1.0 - exp(-dt / 0.070));
      if (abs(nextT - target) < 0.003) nextT = target;
    }
    float outBgL = bgL;
    if (is_dark > 0.5) {
      outBgL = max(bgL, mx1);
      if (outBgL < 0.08 && u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {
        ivec2 psz = textureSize(u_peak, 0);
        if (psz.x >= 32 && sid < psz.y) {
          for (int lx = 0; lx < 32; lx++) {
            float y = texelFetch(u_peak, ivec2(lx, sid), 0).r;
            if (y > outBgL) {
              outBgL = y;
              if (outBgL >= 0.08) break;
            }
          }
        }
      }
    }
    o = vec4(mb_pack16(nextT), latch, clamp(outBgL, 0.0, 1.0));
  }`;
  // The state of bare adaptive words over time (veilRunUpdates): each slot's texel tracks which side of grey its words
  // sit on (g: 1 dark) and how far short of 4.5:1 what is behind them leaves them (r), eased towards what is behind them
  // now over u_param.w seconds; a slot new takes it at once (a = 1: kept).
  const VEIL_FS = `#version 300 es
  precision highp float;
  precision highp int;
  uniform highp sampler2D u_bd;
  uniform highp sampler2D u_prev;
  uniform vec4 u_map;
  uniform vec4 u_uvc;
  uniform vec4 u_box;
  uniform vec4 u_ink;
  uniform vec4 u_param;
  out vec4 o;
  vec3 backdrop(vec2 p) {
    return textureLod(u_bd, clamp(p * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw), 0.0).rgb;
  }
  float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
  ${BARE_INK_GLSL}
  void main() {
    vec3 r = mb_backdrop_wcag_range(u_box.xy, max(u_box.zw, vec2(1.0)));
    vec3 ink = mb_bare_ink_pick(u_ink.rgb, r);
    float yi = mb_wcag_luma(ink);
    float cr = yi < r.x ? (r.y + 0.05) / (yi + 0.05) : (yi + 0.05) / (r.z + 0.05);
    vec2 want = vec2(1.0 - smoothstep(2.0, 4.5, cr), luma(ink) < 0.5 ? 1.0 : 0.0);
    vec4 prev = texelFetch(u_prev, ivec2(int(u_param.z + 0.5), 0), 0);
    float k = (u_param.x > 0.5 || prev.a < 0.5) ? 1.0 : (u_param.y <= 0.0 ? 0.0 : 1.0 - exp(-u_param.y / u_param.w));
    vec2 now = mix(prev.rg, want, k);
    // (kept in 8 bits: a step under half of one is lost, so within three of where it goes it is there;
    // b carries exact convergence so async readback never stops early on short dt or high refresh rates)
    if (abs(now.x - want.x) < 0.013) now.x = want.x;
    if (abs(now.y - want.y) < 0.013) now.y = want.y;
    o = vec4(now, (now.x == want.x && now.y == want.y) ? 1.0 : 0.0, 1.0);
  }`;

  // ---- programs: non-blocking parallel compile + paced idle prewarm ----
  // setupGL starts only the two tiny fast-path programs (rect and flat, ~20 lines of GLSL) so context setup and resize
  // never stall behind heavy compiles. Each frame's startNeeded() starts only the kinds, post-blur modes, and adaptive
  // programs that frame draws with, pacing heavy links on interactive software or slow non-KHR renderers. With
  // KHR_parallel_shader_compile outside captures and tests, presentCached() checks non-blocking COMPLETION_STATUS_KHR
  // and defers drawing via rAF while shaders compile off-thread, preventing multi-second main-thread freezes on cold
  // load. After first paint, pace common links one at a time with KHR. Without KHR, eligible hardware
  // can use idle budget and fences for the first three glass programs only.
  function compileRaw(type, src) {
    const s = gl.createShader(type);
    gl.shaderSource(s, src);
    gl.compileShader(s);
    return s;
  }

  // a program of `vsShader` and the fragment shader `fsSrc` compiled and linked, not waited for
  function startLink(vsShader, fsSrc, label) {
    const fs = compileRaw(gl.FRAGMENT_SHADER, fsSrc);
    const p = gl.createProgram();
    gl.attachShader(p, vsShader);
    gl.attachShader(p, fs);
    gl.linkProgram(p);
    return { p, vs: vsShader, fs, label };
  }

  // a started program waited for: it, or null where the context is lost (every link fails then: what it is given back
  // makes them all again); else what failed thrown, with the logs of its program and shaders. Its fragment shader let
  // go of either way.
  function finishLink(pend) {
    const { p, vs: vsShader, fs, label } = pend;
    try {
      if (gl.getProgramParameter(p, gl.LINK_STATUS)) return p;
      if (gl.isContextLost && gl.isContextLost()) {
        gl.deleteProgram(p);
        return null;
      }
      const plog = gl.getProgramInfoLog(p) || '';
      const vlog = vsShader && !gl.getShaderParameter(vsShader, gl.COMPILE_STATUS) ? ('VS: ' + gl.getShaderInfoLog(vsShader) + '\n') : '';
      // Only a failed vertex compile invalidates its cache entry. A fragment failure
      // leaves a good vertex available to the other programs sharing it.
      if (vlog && vsAd) {
        for (const [key, shader] of vsAd) {
          if (shader !== vsShader) continue;
          vsAd.delete(key);
          gl.deleteShader(shader);
          break;
        }
      }
      const flog = fs && !gl.getShaderParameter(fs, gl.COMPILE_STATUS) ? ('FS: ' + gl.getShaderInfoLog(fs) + '\n') : '';
      gl.deleteProgram(p);
      throw new Error(`${label}: ${vlog}${flog}${plog || 'link failed'}`);
    } finally {
      pend.done = true;
      if (fs) gl.deleteShader(fs);
    }
  }

  // a program started and never adopted, let go of (in `g`: a window's context, as it closes or stops)
  function dropPending(pend, g = gl) {
    if (!pend || pend.done || !g) return;
    pend.done = true;
    try { if (pend.p) g.deleteProgram(pend.p); } catch (e) { /* its context gone */ }
    try { if (pend.fs) g.deleteShader(pend.fs); } catch (e) { /* its context gone */ }
    pend.p = null;
    pend.fs = null;
  }

  function stopPrewarmAndPending() {
    cancelPrewarm();
    cancelShaderWait();
    if (gl && !(gl.isContextLost && gl.isContextLost())) {
      for (const pend of pendingProgs) dropPending(pend, gl);
      for (const pend of pendingPostProgs) dropPending(pend, gl);
      for (const pend of [pendingFlat, pendingRect, pendingAd, pendingAdPeak]) dropPending(pend, gl);
      if (veil && veil.pending) { dropPending(veil.pending, gl); veil.pending = null; }
      dropPendingFences(pendingFences, gl);
    }
    pendingProgs = new Array(PROGRAM_COUNT).fill(null);
    pendingPostProgs = new Array(POST_MODES + 1).fill(null);
    pendingFlat = null;
    pendingRect = null;
    pendingAd = null;
    pendingAdPeak = null;
    startNeededPending = [];
    for (let i = 0; i < wins.length; i++) {
      const s = wins[i];
      if (!s || s.closed || s.wid === winActive) continue;
      clearPrewarmTimer(s.prewarmTimer, s.prewarmIsIdle);
      cancelShaderWaitSlot(s.shaderWaitRaf, s.win);
      if (s.gl && !(s.gl.isContextLost && s.gl.isContextLost())) {
        for (const pend of s.pendingProgs || []) dropPending(pend, s.gl);
        for (const pend of s.pendingPostProgs || []) dropPending(pend, s.gl);
        for (const pend of [s.pendingFlat, s.pendingRect, s.pendingAd, s.pendingAdPeak]) dropPending(pend, s.gl);
        if (s.veil && s.veil.pending) { dropPending(s.veil.pending, s.gl); s.veil.pending = null; }
        dropPendingFences(s.pendingFences, s.gl);
        dropPrewarmTarget(s.prewarmTarget, s.gl);
      }
      s.prewarmTimer = 0;
      s.prewarmIsIdle = false;
      s.prewarmInFlight = null;
      s.prewarmPlan = null;
      s.prewarmPolls = 0;
      s.prewarmNeedIdle = false;
      s.prewarmQueued = false;
      s.prewarmTarget = null;
      s.shaderWaitRaf = 0;
      s.pendingProgs = new Array(PROGRAM_COUNT).fill(null);
      s.pendingPostProgs = new Array(POST_MODES + 1).fill(null);
      s.pendingFlat = s.pendingRect = s.pendingAd = s.pendingAdPeak = null;
      s.startNeededPending = [];
    }
  }

  function clearPrewarmTimer(id, isIdle) {
    if (!id) return;
    try {
      if (isIdle && typeof cancelIdleCallback === 'function') cancelIdleCallback(id);
      else if (typeof clearTimeout === 'function') clearTimeout(id);
    } catch (e) { /* timer already fired or window gone */ }
  }

  function dropPrewarmTarget(t = prewarmTarget, g = gl) {
    if (!t) return;
    if (g) {
      try { g.deleteFramebuffer(t.fb); } catch (e) { /* context gone */ }
      try { g.deleteTexture(t.t); } catch (e) { /* context gone */ }
    }
    if (t === prewarmTarget) prewarmTarget = null;
  }

  function cancelPrewarm() {
    clearPrewarmTimer(prewarmTimer, prewarmIsIdle);
    prewarmTimer = 0;
    prewarmIsIdle = false;
    if (prewarmInFlight && prewarmInFlight.drawFence) releaseFence(prewarmInFlight.drawFence, true);
    prewarmInFlight = null;
    prewarmPlan = null;
    prewarmPolls = 0;
    prewarmNeedIdle = false;
    prewarmQueued = false;
    dropPrewarmTarget(prewarmTarget, gl);
  }

  function cancelShaderWaitSlot(id, winObj) {
    if (!id) return;
    try {
      const caf = winObj ? winObj.cancelAnimationFrame : (typeof cancelAnimationFrame === 'function' ? cancelAnimationFrame : null);
      if (typeof caf === 'function') caf.call(winObj || globalThis, id);
    } catch (e) { /* window gone */ }
  }

  function cancelShaderWait() {
    cancelShaderWaitSlot(shaderWaitRaf, winActive === 0 ? null : wins[winActive]?.win);
    shaderWaitRaf = 0;
  }

  function dropPendingFences(list, g = gl) {
    if (!list || !list.length) return;
    for (let i = 0; i < list.length; i++) {
      const f = list[i];
      if (!f) continue;
      if (f.sync && g && typeof g.deleteSync === 'function') {
        try { g.deleteSync(f.sync); } catch (e) { /* context gone */ }
      }
      f.sync = null;
      f.signaled = true;
    }
    list.length = 0;
  }

  // (the context made again or lost: what was started in it is nothing now, and any scheduled prewarm/wait never runs)
  function resetPendingState() {
    blPyCache = null;
    glGen++;
    if (winActive === 0) {
      endColdTurn(coldDraws);
      coldDraws = undefined;
      clearIdlePrewarmHandle();
    }
    vsAd = null;
    cancelPrewarm();
    cancelShaderWait();
    dropPendingFences(pendingFences, gl);
    shaderWaitStart = 0;
    shaderWaitReadyCount = 0;
    shaderWaitHidden = false;
    shaderDeferred = false;
    startNeededGen = -1;
    startNeededScale = 0;
    startNeededPending = [];
    pendingProgs = new Array(PROGRAM_COUNT).fill(null);
    pendingPostProgs = new Array(POST_MODES + 1).fill(null);
    pendingFlat = null;
    pendingRect = null;
    pendingAd = null;
    pendingAdPeak = null;
  }

  const hasOwnProg = (kind) => (kind >= 0 && kind <= 11) || kind === 16;
  const isLiquidSpecKind = (kind) => kind === MB_KIND_LIQUID_SINGLE || kind === MB_KIND_LIQUID_REG || kind === MB_KIND_LIQUID_CLEAR;
  // Specialize liquid glass (kind 6) into small, feature-pruned programs with a float32 safety band around col.a=0.105:
  //   6  : merged liquid group (a_pad.w = f32[o + 23] > 0)
  //   13 : bubble-tail single liquid glass (a_pad.w = f32[o + 23] < -0.5) or boundary sliver [0.104..0.106]
  //   18 : regular single liquid glass (col.a > 0.106, no bubble tail -> no droplet, no clear branch, no Bezier tail)
  //   19 : clear / droplet single liquid glass (col.a <= 0.104, no bubble tail -> no regular glass, no Bezier tail)
  function liquidKindFor(o) {
    const padW = f32[o + 23];
    if (padW > 0) return 6;
    if (padW < -0.5) return MB_KIND_LIQUID_SINGLE;
    const a = f32[o + 11];
    if (a > 0.106) return MB_KIND_LIQUID_REG;
    if (a <= 0.104) return MB_KIND_LIQUID_CLEAR;
    return MB_KIND_LIQUID_SINGLE;
  }
  // Background idle prewarm order: lightweight UI kinds + image/cached-group blit (kind 4) first, then adaptive text
  // (kinds 7/11), then blur passes (basic + dual-scale liquid glass), then glass/lens kinds and adaptive ink samplers.
  // Never prewarms the fallback all-kinds uber-shader (ONE_KIND=-1) or rare modes (hole, bubble-tail liquid, contained,
  // progressive): those compile on demand in parallel.
  const PREWARM_PLAN = [
    { type: 'kind', idx: 16 },
    { type: 'kind', idx: 1 },
    { type: 'kind', idx: 2 },
    { type: 'kind', idx: 4 },
    { type: 'kind', idx: 7 },
    { type: 'kind', idx: 11 },
    { type: 'kind', idx: 0 },
    { type: 'kind', idx: 10 },
    { type: 'kind', idx: 3 },
    { type: 'post', mode: 1 },
    { type: 'post', mode: 2 },
    { type: 'post', mode: 8 },
    { type: 'post', mode: 5 },
    { type: 'post', mode: 6 },
    { type: 'kind', idx: 5 },
    { type: 'kind', idx: MB_KIND_LIQUID_REG },
    { type: 'kind', idx: MB_KIND_LIQUID_CLEAR },
    { type: 'kind', idx: 6 },
    { type: 'kind', idx: 8 },
    { type: 'ad', peak: false },
    { type: 'ad', peak: true },
  ];
  // Promote only entries already in the bounded plan. Keep [11, 8, 6] first so the
  // 3-item non-KHR cap stays unchanged, and put MB_KIND_LIQUID_CLEAR / MB_KIND_LIQUID_REG
  // directly after them so clear lenses warm before dual-scale blur and adaptive samplers.
  const glassFirst = [11, 8, 6, MB_KIND_LIQUID_CLEAR, MB_KIND_LIQUID_REG, 'post5', 'post6', 'ad', 'peak', 5];
  const priority = item => {
    const rank = glassFirst.indexOf(item.type === 'kind' ? item.idx :
      item.type === 'post' ? 'post' + item.mode : item.peak ? 'peak' : 'ad');
    return rank < 0 ? glassFirst.length : rank;
  };
  const GLASS_PREWARM_PLAN = PREWARM_PLAN.slice().sort((a, b) => priority(a) - priority(b));
  const NOKHR_GLASS_PREWARM_LIMIT = 3;
  const NOKHR_PREWARM_MIN_BUDGET_MS = 4;
  const NOKHR_PREWARM_MAX_RETRIES = 8;
  const HARDWARE_RENDERER_RE = /\b(?:Adreno|Mali|Immortalis|PowerVR|Apple\s*(?:M\d|A\d|GPU)|NVIDIA|GeForce|AMD|Radeon|Intel|Xclipse|Tegra)\b/i;
  const PREWARM_DELAY_MS = 80;
  const PREWARM_GAP_MS = 12;
  const PREWARM_IDLE_QUIET_MS = 8;
  const PREWARM_IDLE_TIMEOUT_MS = 48;
  const PREWARM_POLL_MS = 12;
  const PREWARM_POLL_SLOW_MS = 200;
  const PREWARM_POLL_BACKOFF_AT = 20;
  const PREWARM_MAX_POLLS = 100;
  const SHADER_WAIT_MAX_MS = 20000;
  const SHADER_WAIT_FENCE_MAX_MS = 5000;
  // Renderers that compile pipelines on first draw, paced as cold draws from the first frame.
  const SOFTWARE_RENDERER_RE = /\b(?:SwiftShader|llvmpipe|softpipe|swrast|Microsoft Basic Render|Apple Software Renderer|Software Rasterizer|WARP)\b/i;
  // A visible non-KHR link wait at least this long promotes an unlisted renderer to cold draws.
  const COLD_DRAW_SLOW_FENCE_MS = 400;
  // One private first draw at a time across this origin's pages.
  const COLD_DRAW_LOCK = 'invar-cold-first-draw';
  const FULL_PROGRAM_INDICES = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, MB_KIND_LIQUID_SINGLE,
    MB_KIND_LIQUID_REG, MB_KIND_LIQUID_CLEAR, MB_KINDS];
  const PFS_BODY = PFS.slice('#version 300 es\n'.length);

  // (the glass passes' vertex shader and adaptive instances' vertex shader: made as the first of them is)
  function ensurePvs() {
    if (!pvs) pvs = compileRaw(gl.VERTEX_SHADER, PVS);
    return pvs;
  }
  function instanceVertex(kind) {
    const key = vertexKind(kind);
    if (key === null) return vs;
    if (!vsAd) vsAd = new Map();
    if (!vsAd.has(key)) vsAd.set(key, compileRaw(gl.VERTEX_SHADER, vertexSource(key)));
    return vsAd.get(key);
  }

  // program `idx` (MB_KINDS: of any kind) compiled and linked, not waited for
  function startProg(idx) {
    const kind = idx > PLAIN_BOX ? SHORT_KINDS[idx - PLAIN_BOX - 1] :
      idx === PLAIN_GLYPH ? 1 : idx === PLAIN_BOX ? 16 : idx === MB_KINDS ? -1 : idx;
    const short = idx > MB_KINDS;
    const fs = fragmentSource(kind, short, winActive === 0 && !!coldDraws);
    const pend = startLink(instanceVertex(kind), fs, 'kind ' + kind + (short ? ' short clip' : ''));
    pend.idx = idx;
    pend.kind = kind;
    return pend;
  }
  function startPostMode(mode) {
    const pend = startLink(ensurePvs(), `#version 300 es\n#define POST_MODE ${mode}\n` + PFS_BODY, 'post ' + mode);
    pend.postMode = mode;
    return pend;
  }

  // a kind's program waited for and its samplers set, or null where its context is lost
  function finishProg(pend) {
    const p = finishLink(pend);
    if (!p) return null;
    const u = {};
    for (const n of ['u_vp', 'u_origin', 'u_scale', 'u_top', 'u_blur_layer', 'u_gamut', 'u_atlas', 'u_img', 'u_img_mips', 'u_bd', 'u_map', 'u_uvc', 'u_gb', 'u_shape', 'u_rad', 'u_n', 'u_through', 'u_glight', 'u_ad', 'u_ad_box', 'u_ad_n', 'u_ad_cur', 'u_veil']) {
      u[n] = gl.getUniformLocation(p, n);
    }
    useGl(p);
    progNow = p;
    if (u.u_atlas) gl.uniform1i(u.u_atlas, 0);
    if (u.u_img) gl.uniform1i(u.u_img, 1);
    if (u.u_img_mips) gl.uniform1i(u.u_img_mips, 1);
    if (u.u_bd) gl.uniform1i(u.u_bd, 2);
    if (u.u_ad) gl.uniform1i(u.u_ad, 4);
    if (u.u_veil) gl.uniform1i(u.u_veil, 5);
    return { p, u, gen: progGen - 1, adCurSent: -1 };
  }

  function finishPostMode(pend) {
    const p = finishLink(pend);
    if (!p) return null;
    const u = {};
    for (const n of ['u_src', 'u_lv1', 'u_lv2', 'u_lv3', 'u_a', 'u_b', 'u_c']) u[n] = gl.getUniformLocation(p, n);
    useGl(p);
    progNow = p;
    if (u.u_src) gl.uniform1i(u.u_src, 0);
    if (u.u_lv1) gl.uniform1i(u.u_lv1, 1);
    if (u.u_lv2) gl.uniform1i(u.u_lv2, 2);
    if (u.u_lv3) gl.uniform1i(u.u_lv3, 3);
    return { p, u };
  }

  const progIdx = (kind) => (kind >= 0 && (hasOwnProg(kind) || isLiquidSpecKind(kind)) ? kind : MB_KINDS);
  // (one started adopted, else compiled now; null where the context is lost)
  function getProg(idx, vertexOnly = false) {
    let k = progs[idx];
    if (k) return k;
    const pend = pendingProgs[idx] || startProg(idx);
    pendingProgs[idx] = null;
    if (pend.prepared) {
      k = pend.prepared;
      pend.done = true;
    } else k = finishProg(pend);
    if (k && vertexOnly) {
      // The link is finished, but the raster pass is still owed. A layer or
      // replacement frame can take the same program without linking it again.
      pend.prepared = k;
      pend.fs = null;
      pend.done = false;
      pendingProgs[idx] = pend;
    } else if (k) progs[idx] = k;
    return k;
  }

  function getPostMode(mode) {
    let pm = postProgs[mode];
    if (pm) return pm;
    const pend = pendingPostProgs[mode] || startPostMode(mode);
    pendingPostProgs[mode] = null;
    pm = finishPostMode(pend);
    if (pm) postProgs[mode] = pm;
    return pm;
  }

  // the flat colour's program (a band's inside, drawBanded), the sharp rect's (isSimpleRect), and the adaptive ink's:
  // each linked as it is first drawn with (or adopted from what was started); false where the context is lost
  function ensureProgFlat() {
    if (progFlat) return true;
    const pend = pendingFlat || startLink(vs, FS_FLAT, 'flat');
    pendingFlat = null;
    const p = finishLink(pend);
    if (!p) return false;
    progFlat = p;
    ufVp = gl.getUniformLocation(p, 'u_vp');
    return true;
  }
  function ensureProgRect() {
    if (progRect) return true;
    const pend = pendingRect || startLink(vs, FS_RECT, 'rect');
    pendingRect = null;
    const p = finishLink(pend);
    if (!p) return false;
    progRect = p;
    urVp = gl.getUniformLocation(p, 'u_vp');
    urScale = gl.getUniformLocation(p, 'u_scale');
    urTop = gl.getUniformLocation(p, 'u_top');
    urBlur = gl.getUniformLocation(p, 'u_blur_layer');
    return true;
  }
  function ensureAdProg() {
    if (adProg) return true;
    const pend = pendingAd || startLink(ensurePvs(), AD_FS, 'adaptive');
    pendingAd = null;
    const p = finishLink(pend);
    if (!p) return false;
    adProg = p;
    ADU = {};
    for (const n of ['u_bd', 'u_prev', 'u_peak', 'u_map', 'u_uvc', 'u_box', 'u_param']) ADU[n] = gl.getUniformLocation(p, n);
    return true;
  }
  function ensureAdPeakProg() {
    if (adPeakProg) return true;
    const pend = pendingAdPeak || startLink(ensurePvs(), AD_PEAK_FS, 'ad_peak');
    pendingAdPeak = null;
    const p = finishLink(pend);
    if (!p) return false;
    adPeakProg = p;
    ADPU = {};
    for (const n of ['u_bd', 'u_map', 'u_uvc', 'u_box']) ADPU[n] = gl.getUniformLocation(p, n);
    return true;
  }

  function calcDualGlassW(o, kind, blur, isClearLiq) {
    if (kind !== 6 || isClearLiq) return 0;
    const colCh = Math.max(f32[o + 8], f32[o + 9], f32[o + 10]) - Math.min(f32[o + 8], f32[o + 9], f32[o + 10]);
    let gLo = Math.min(Math.max((f32[o + 11] - 0.02) / 0.085, 0), 1); gLo = gLo * gLo * (3 - 2 * gLo);
    let gNeu = Math.min(Math.max((f32[o + 11] - 0.405) / 0.095, 0), 1); gNeu = 1 - gNeu * gNeu * (3 - 2 * gNeu);
    let gCh = Math.min(Math.max((colCh - 0.08) / 0.08, 0), 1); gCh = gCh * gCh * (3 - 2 * gCh);
    let gTa = Math.min(Math.max((f32[o + 11] - 0.72) / 0.08, 0), 1); gTa = 1 - gTa * gTa * (3 - 2 * gTa);
    let dualB = Math.min(Math.max((blur - 0.2) / 0.7, 0), 1); dualB = dualB * dualB * (3 - 2 * dualB);
    let dualHi = Math.min(Math.max((blur - 3.5) / 1.0, 0), 1); dualHi = 1 - dualHi * dualHi * (3 - 2 * dualHi);
    const minDim = Math.min(f32[o + 2], f32[o + 3]);
    let dualSz = Math.min(Math.max((minDim - 16.0) / 12.0, 0), 1); dualSz = dualSz * dualSz * (3 - 2 * dualSz);
    let tallT = Math.min(Math.max((minDim - 44.0) / 18.0, 0), 1); tallT = tallT * tallT * (3 - 2 * tallT);
    const dualBase = 0.68 + 0.18 * tallT;
    return dualBase * dualB * dualHi * dualSz * gLo * Math.max(gNeu, gCh * gTa);
  }

  function blurDownsamplePlan(sp, maxK, thresh24) {
    let k = 0;
    if (thresh24 && sp >= 2.4) k = 1;
    while (k < maxK && sp / (1 << (k + 1)) >= 2) k++;
    const sk = sp / (1 << k);
    const pre = k > 0 ? 0.75 * (1 - Math.pow(0.25, k)) / 3 + 1 / 6 : 0;
    return { k, sg: Math.sqrt(Math.max(sk * sk - pre, 0)) };
  }

  // A progressive blur's level j of k, its Gaussian's deviation in whole-size pixels (glass_damage.h mb_prog_level_px):
  // sp^(j/k), but with three levels the middle one at the soft scroll edge's core, 3.25 of its 32
  function progLevelPx(sp, j, k) {
    const s = Math.max(sp, 1);
    if (k === 3 && j === 2) {
      const s1 = Math.pow(s, 1 / 3);
      return Math.min(Math.pow(s, 2 / 3), Math.max(s1 * 1.35, s * 0.1015625));
    }
    return Math.pow(s, j / k);
  }
  function progEdgeReach(blur, fadeSpan) {
    const pm = 2 * blur - 0.55 * Math.abs(fadeSpan);
    return pm > 0 ? pm : 0;
  }
  // What a progressive blur's capture reaches past its box (glass_damage.h mb_prog_capture_reach): up to 2 blurs past
  // each edge it fades out at, tightened by 0.55 * |fade|, within its clip; [x0, y0, x1, y1] in points
  function progCaptureReach(a, blur, box) {
    if (blur <= 0) return box;
    if (f32[a + 53] !== 0) {
      const pm = progEdgeReach(blur, f32[a + 53]);
      if (pm > 0) box[1] = Math.min(box[1], Math.max(box[1] - pm, f32[a + 17]));
    }
    if (f32[a + 55] !== 0) {
      const pm = progEdgeReach(blur, f32[a + 55]);
      if (pm > 0) box[3] = Math.max(box[3], Math.min(box[3] + pm, f32[a + 19]));
    }
    if (f32[a + 57] !== 0) {
      const pm = progEdgeReach(blur, f32[a + 57]);
      if (pm > 0) box[0] = Math.min(box[0], Math.max(box[0] - pm, f32[a + 16]));
    }
    if (f32[a + 59] !== 0) {
      const pm = progEdgeReach(blur, f32[a + 59]);
      if (pm > 0) box[2] = Math.max(box[2], Math.min(box[2] + pm, f32[a + 18]));
    }
    return box;
  }
  function glassBlurPlan(o, kind, sc) {
    const isContained = kind === 5 && f32[o + 7] < 0;
    const isProgressive = kind === 5 && f32[o + 22] < -0.5;
    const rawBlur = (kind === 6 && f32[o + 7] < 0) ? 0 : Math.abs(f32[o + 7]);
    const isClearLiq = kind === 6 && f32[o + 7] >= -0.001 && f32[o + 7] <= 0.1 && f32[o + 11] < 0.12;
    const blur = (isClearLiq && f32[o + 11] > 0.01 && rawBlur < 0.1) ? 1.2 : rawBlur;
    let dualW = calcDualGlassW(o, kind, blur, isClearLiq);
    let isDual = dualW > 0.005;
    let dualWsp = isDual ? 14.0 : 0.0;
    let sharpFade = Math.min(Math.max((blur - 1.5) / 1.5, 0), 1);
    sharpFade = sharpFade * sharpFade * (3 - 2 * sharpFade);
    const crisp = Math.min(dualW / 0.10, 1.0);
    const sp = blur * (1.0 - crisp * (1.0 - sharpFade)) * sc;
    let k = 0;
    if (sp >= 2.4) k = 1;
    while (k < 3 && sp / (1 << (k + 1)) >= 2) k++;
    if (isDual && k === 0 && sc >= 2.0) k = 1;
    if (isProgressive) {
      if (sp >= 2.5 && k < 2) k = 2;
      else if (k === 0 && sp > 0.5) k = 1;
    }
    if (k >= 3) { isDual = false; dualW = 0; dualWsp = 0; }
    const sk = sp / (1 << k);
    const pre = k > 0 ? 0.75 * (1 - Math.pow(0.25, k)) / 3 + 1 / 6 : 0;
    const sg = Math.sqrt(Math.max(sk * sk - pre, 0));
    return { isContained, isProgressive, isClearLiq, blur, dualW, isDual, dualWsp, sp, k, sg };
  }

  // Routes plain non-adaptive tid===0 instances onto base-VS programs so typical first frames compile only ONE_KIND 1
  // and 16 instead of also pulling in VS_AD for kinds 0 and 11:
  //   - kind 11 with slot 23 === 0 (no adaptive ink) shares ONE_KIND 1 (base VS).
  //   - kind 0 with slots 22 & 23 === 0 (no notch cut, bubble tail, or adaptive ink) shares ONE_KIND 16 (base VS).
  // Shared by startNeeded and drawFrame so program pre-start and run batching stay in lockstep.
  function basicKind(k, o) {
    if (k === 11 && f32[o + 23] === 0) return 1;
    if (k === 0 && f32[o + 23] === 0 && f32[o + 22] === 0) return 16;
    return progIdx(k);
  }

  // The VS can only clear clip radii. Shape corners (36..39) are independent of these two clips.
  function plainClip(o, sc) {
    if (f32[o + 44] !== 0 || f32[o + 45] !== 0 || f32[o + 46] !== 0 || f32[o + 47] !== 0) return false;
    if (f32[o + 24] === 0 && f32[o + 25] === 0 && f32[o + 26] === 0 && f32[o + 27] === 0) return true;

    const kind = f32[o + 5];
    const box = kind === 0 || kind === 16;
    if ((!box && kind !== 1 && kind !== 11) || f32[o + 20] !== 0 || f32[o + 23] !== 0 ||
        (kind === 0 && f32[o + 22] !== 0) || f32[o + 32] !== 0 || f32[o + 35] !== 0 ||
        !(sc >= 0.25 && sc <= 16)) return false;
    const x = f32[o], y = f32[o + 1], w = f32[o + 2], h = f32[o + 3];
    // (the rounded rect it is cut to whole: 60-63; its square cut, 16-19, is cut hard by every variant)
    const x0 = f32[o + 60], y0 = f32[o + 61], x1 = f32[o + 62], y1 = f32[o + 63];
    if (!(w > 0 && h > 0 && x0 < x1 && y0 < y1 &&
          x >= -32768 && y >= -32768 && x + w <= 32768 && y + h <= 32768 &&
          x0 >= -32768 && y0 >= -32768 && x1 <= 32768 && y1 <= 32768)) return false;

    // Bound every fragment by the VS quad plus half a pixel and room for highp rounding
    // at the coordinate limits above. Measure inward from each of the four clip edges.
    const grow = (box ? 1 : 0) + 0.5 / sc + 0.125;
    const left = x - x0 - grow, top = y - y0 - grow;
    const right = x1 - (x + w) - grow, bottom = y1 - (y + h) - grow;
    const band = 1 + 2 / sc;
    for (let i = 0; i < 4; i++) {
      const r = f32[o + 24 + i];
      if (r === 0) continue;
      const R = 1.25 * r;
      if (!(R > 0 && R <= 32768 && f32[o + 28 + i] === 1)) return false;
      const a = i === 0 || i === 3 ? left : right, b = i < 2 ? top : bottom;
      if (a > R || b > R) continue; // outside mb_sd_clip's corner test
      // For s == 1 there is no capsule tail. Inside this circle mb_clip_corner returns
      // at most -band, so taking its max with the rectangle cannot change coverage.
      const dx = Math.max(R - a, 0), dy = Math.max(R - b, 0);
      if (!(R > band && dx * dx + dy * dy < (R - band) * (R - band))) return false;
    }
    return true;
  }

  // An outer intersection or exclusion always needs the full shader. Shadows and regular
  // liquid also require zero inner radii. For the other three kinds only smoothness must be zero.
  function shortClip(base, o) {
    if (SHORT_INDEX[base] === undefined) return false;
    if (f32[o + 44] !== 0 || f32[o + 45] !== 0 || f32[o + 46] !== 0 || f32[o + 47] !== 0) return false;
    const i = o + (roundClipKind(base) ? 28 : 24);
    return f32[i] === 0 && f32[i + 1] === 0 && f32[i + 2] === 0 && f32[i + 3] === 0;
  }

  // A ready full program covers both clips. A ready optional one needn't wait for speculative
  // prewarm, but synchronous layer draws must honor a full program required elsewhere in the frame.
  function clipProgram(base, plain, needed) {
    if (plain === undefined) return base;
    const full = pendingProgs[base];
    return progs[base] || (full && (!progs[plain] || needed.includes(full))) ? base : plain;
  }

  // Keep unstarted requests separate from real handles. Nonnegative keys are
  // program indices, negative keys are post modes (which start at one).
  function startFrameLink(needed, key) {
    const post = key < 0, i = post ? -key : key;
    if (post ? postProgs[i] : progs[i]) return false;
    const pending = post ? pendingPostProgs : pendingProgs;
    const p = pending[i] || (pending[i] = post ? startPostMode(i) : startProg(i));
    needed.push(p);
    return true;
  }

  function needsFirstDraw(p) {
    return !p.done && (p.postMode !== undefined || (p.idx !== undefined && p.idx !== MB_KINDS));
  }

  // A link and its first draw share one turn. Even a signaled link from a
  // replaced frame needs that draw before we submit another program.
  function startFrameBatch(needed, paced) {
    if (paced && needed.some(needsFirstDraw)) return;
    const links = needed.links;
    while (links.length) {
      if (startFrameLink(needed, links.shift()) && paced) break;
    }
    if (!links.length) needed.links = null;
  }

  // Scan once for the frame's kinds, post modes and adaptive programs. Only
  // interactive software rendering splits the resulting links across frames.
  // Cached per (f32Gen, sc) so repeated polls, adaptive settle ticks, and multi-part dirty draws are O(1).
  function startNeeded(n, sc, paced = false) {
    if (n <= 0) return [];
    if (progsAll && progRect && progFlat && (!veil.pending || veil.prog)) {
      startNeededGen = f32Gen;
      startNeededScale = sc;
      startNeededPending = [];
      return startNeededPending;
    }
    if (startNeededGen === f32Gen && startNeededScale === sc) {
      if (startNeededPending.length) {
        let j = 0;
        for (let i = 0; i < startNeededPending.length; i++) {
          const p = startNeededPending[i];
          if (p && !p.done) startNeededPending[j++] = p;
        }
        startNeededPending.length = j;
      }
      if (!veil.prog && veil.pending && !veil.pending.done && !startNeededPending.includes(veil.pending)) {
        startNeededPending.push(veil.pending);
      }
      if (startNeededPending.links) startFrameBatch(startNeededPending, paced);
      return startNeededPending;
    }
    const needed = [];
    if (!veil.prog && veil.pending && !veil.pending.done) needed.push(veil.pending);
    let plainBox = false, plainGlyph = false;
    let seenKinds = 0, seenPosts = 0, seenRect = false, seenFlat = false, seenAd = false, seenAdPeak = false;
    const track = (pend) => { if (pend && !pend.done) needed.push(pend); };
    // Keep first-use order, but let any later run (including a texture or lens child)
    // require the full program before starting a link for this kind.
    const order = [];
    let fullKinds = 0;
    const request = (base, o = -1) => {
      if (progs[base]) return;
      const bit = 1 << base;
      if (!(seenKinds & bit)) {
        seenKinds |= bit;
        order.push(base);
      }
      if (!(fullKinds & bit) && (o < 0 || !shortClip(base, o))) fullKinds |= bit;
    };
    const start = (key) => {
      if (key >= 0 && progs[key]) return;
      if (paced) (needed.links ||= []).push(key);
      else startFrameLink(needed, key);
    };
    const startPost = (mode) => {
      if (postProgs[mode]) return;
      const bit = 1 << mode;
      if (!(seenPosts & bit)) {
        seenPosts |= bit;
        start(-mode);
      }
    };
    const startAd = (dark) => {
      if (!adProg) {
        if (!pendingAd) pendingAd = startLink(ensurePvs(), AD_FS, 'adaptive');
        if (!seenAd) { seenAd = true; track(pendingAd); }
      }
      if (dark && !adPeakProg) {
        if (!pendingAdPeak) pendingAdPeak = startLink(ensurePvs(), AD_PEAK_FS, 'ad_peak');
        if (!seenAdPeak) { seenAdPeak = true; track(pendingAdPeak); }
      }
    };
    const fusedOn = H.env('INVAR_BLUR_FUSED') !== '0' && !(coldDraws && winActive === 0);
    for (let i = 0; i < n; i++) {
      const o = i * INST;
      const kind = Math.round(f32[o + 5]);
      if (kind === 12) continue;
      if (kind === 14) {
        const sigma = Math.abs(f32[o + 7]);
        if (sigma > 0) {
          const { k, sg } = blurDownsamplePlan(sigma * sc, 3, false);
          if (k >= 1) startPost(1);
          if (sg > 0.3) startPost(2);
        }
        continue;
      }
      const tid = f32[o + 20] | 0;
      if (kind === 8) {
        request(8);
        const sp = f32[o + 7] * sc;
        if (sp > 0.25) {
          const { k: lk, sg } = blurDownsamplePlan(sp, 2, true);
          if (lk >= 1) startPost(1);
          if (sg > 0.3) startPost(2);
        }
        const childN = lensChildren(i, n);
        for (let c = i + 1; c <= i + childN; c++) {
          const ck = Math.round(f32[c * INST + 5]);
          if (ck === 5 || ck === 6 || ck === 8 || ck === 9 || ck === 12 || ck === 14 || ck === 15 || (f32[c * INST + 20] | 0) < 0) continue;
          request(hasOwnProg(ck) ? ck : MB_KINDS);
        }
        i += childN;
      } else if (kind === 15) {
        request(4);
      } else if (tid < 0) {
        if (kind === 6) request(liquidKindFor(o), o);
        else request(progIdx(kind));
        if (kind === 5 || kind === 6) {
          const bp = glassBlurPlan(o, kind, sc);
          if (bp.isDual) {
            startPost(1);
            const wsk = ((bp.dualWsp > 0 ? bp.dualWsp : 14.0) * sc) / 8.0;
            const wpre = 0.75 * (1.0 - 1.0 / 64.0) / 3.0 + 1.0 / 6.0;
            const wsg = Math.sqrt(Math.max(wsk * wsk - wpre, 0));
            if (bp.k === 1 && wsg >= MB_X4_SG && fusedOn) startPost(8);
            if (wsg > 0.3) startPost(6);
            if (bp.sg > (bp.k > 0 ? 0.55 : 0.3)) startPost(2);
            startPost(5);
          } else if (bp.isProgressive) {
            // (cut round: contained, its capture made over first, mode 3: contained.h)
            if (f32[o + 4] !== 0 || f32[o + 24] > 0 || f32[o + 25] > 0 || f32[o + 26] > 0 || f32[o + 27] > 0 ||
                f32[o + 44] > 0 || f32[o + 45] > 0 || f32[o + 46] > 0 || f32[o + 47] > 0) startPost(3);
            let prevVar = 0;
            for (let j = 1; j <= bp.k; j++) {
              startPost(1);
              const targetPx = progLevelPx(bp.sp, j, bp.k);
              const haveVar = prevVar + 0.75 * (1 << (2 * j - 2));
              const needVar = Math.max(targetPx * targetPx - haveVar, 0);
              const sgJ = Math.sqrt(needVar) / (1 << j);
              if (sgJ > 0.3) {
                if (fusedOn && sgJ <= MB_BLUR_2D_SG) startPost(7);
                if (!fusedOn || sgJ > MB_BLUR_7X7_SG) startPost(2);
              }
              prevVar = Math.max(haveVar, targetPx * targetPx);
            }
            startPost(4);
          } else {
            const contained = bp.isContained && (f32[o + 4] !== 0 ||
              f32[o + 24] > 0 || f32[o + 25] > 0 || f32[o + 26] > 0 || f32[o + 27] > 0 ||
              f32[o + 44] > 0 || f32[o + 45] > 0 || f32[o + 46] > 0 || f32[o + 47] > 0);
            if (contained) startPost(3);
            const useX4 = bp.k >= 2 && !contained && bp.sg > 0.3 && (bp.k >= 3 || bp.sg >= MB_X4_SG) && fusedOn;
            if (useX4) {
              startPost(8);
              if (bp.k >= 3) startPost(1);
            } else if (bp.k >= 1) {
              startPost(1);
            }
            if (bp.sg > 0.3) startPost(2);
          }
          if (adMode > 0 && kind === 6 && f32[o + 14] < -0.5 && !(f32[o + 7] <= 0.1 && f32[o + 11] < 0.12)) {
            const lum = 0.2126 * f32[o + 8] + 0.7152 * f32[o + 9] + 0.0722 * f32[o + 10];
            startAd(f32[o + 11] >= 0.05 && lum < 0.35);
          }
        }
      } else if (kind === 6) {
        request(MB_KINDS);
      } else if (tid === 0 && kind === 0 && isSimpleRect(i)) {
        if (!progRect && !seenRect) {
          seenRect = true;
          if (!pendingRect) pendingRect = startLink(vs, FS_RECT, 'rect');
          track(pendingRect);
        }
      } else {
        const base = tid === 0 ? basicKind(kind, o) : progIdx(kind);
        if (tid === 0 && base === 16 && plainClip(o, sc)) plainBox = true;
        else if (tid === 0 && base === 1 && plainClip(o, sc)) plainGlyph = true;
        else request(base, tid === 0 && base !== MB_KIND_LIQUID_REG ? o : -1);
        if (tid === 0 && kind === 0 && !progFlat && !seenFlat) {
          seenFlat = true;
          if (!pendingFlat) pendingFlat = startLink(vs, FS_FLAT, 'flat');
          track(pendingFlat);
        }
      }
    }
    for (const base of order) {
      start(fullKinds & (1 << base) ? base : clipProgram(base, SHORT_INDEX[base], needed));
    }
    if (plainBox && !(seenKinds & (1 << 16))) start(clipProgram(16, PLAIN_BOX, needed));
    if (plainGlyph && !(seenKinds & (1 << 1))) start(clipProgram(1, PLAIN_GLYPH, needed));
    if (needed.links) startFrameBatch(needed, true);
    if (!progsAll) {
      let missing = !adProg || !adPeakProg;
      if (!missing) {
        for (const i of FULL_PROGRAM_INDICES) if (!progs[i]) { missing = true; break; }
      }
      if (!missing) {
        for (let m = 1; m <= POST_MODES; m++) if (!postProgs[m]) { missing = true; break; }
      }
      if (!missing) progsAll = true;
    }
    startNeededGen = f32Gen;
    startNeededScale = sc;
    startNeededPending = needed;
    return needed;
  }

  const isParallelExt = (ext) => !!(ext && typeof ext.COMPLETION_STATUS_KHR === 'number');
  const hasParallelExt = () => isParallelExt(extParallel);
  const hasFenceSync = () => !!(gl && typeof gl.fenceSync === 'function' && typeof gl.getSyncParameter === 'function' &&
    gl.SYNC_GPU_COMMANDS_COMPLETE === 0x9117 && gl.SYNC_STATUS === 0x9114 &&
    gl.UNSIGNALED === 0x9118 && gl.SIGNALED === 0x9119);
  function issueFence() {
    const f = { sync: null, signaled: false, failed: false };
    try {
      f.sync = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
      if (f.sync) {
        gl.flush();
        pendingFences.push(f);
        return f;
      }
    } catch (e) { /* fall through to synchronous adoption */ }
    releaseFence(f, true);
    return f;
  }
  function releaseFence(f, failed) {
    if (f.sync) {
      try { gl.deleteSync(f.sync); } catch (e) { /* context gone */ }
      f.sync = null;
      const idx = pendingFences.indexOf(f);
      if (idx >= 0) pendingFences.splice(idx, 1);
    }
    f.signaled = true;
    f.failed = failed;
  }
  function fenceReady(f) {
    if (!f || f.signaled) return true;
    let status;
    try { status = gl.getSyncParameter(f.sync, gl.SYNC_STATUS); } catch (e) { /* invalid sync */ }
    if (status === gl.UNSIGNALED) return false;
    releaseFence(f, status !== gl.SIGNALED);
    return true;
  }
  // Attach one shared WebGL2 fenceSync to any unfenced pending programs when KHR_parallel_shader_compile is absent
  // (e.g. Safari/WebKit, Firefox, software renderers), so link completion is polled non-blockingly across rAF/timers.
  function attachFence(pends) {
    if (hasParallelExt() || !hasFenceSync() || !pends || !pends.length) return;
    let unfenced = null;
    for (let i = 0; i < pends.length; i++) {
      const p = pends[i];
      if (p && !p.done && !p.fence) {
        if (!unfenced) unfenced = [];
        unfenced.push(p);
      }
    }
    if (!unfenced) return;
    const f = issueFence();
    for (let i = 0; i < unfenced.length; i++) unfenced[i].fence = f;
  }
  function isPendReady(pend) {
    if (!pend || pend.done) return true;
    if (hasParallelExt()) {
      return !!gl.getProgramParameter(pend.p, extParallel.COMPLETION_STATUS_KHR);
    }
    return fenceReady(pend.fence);
  }

  // Adopt all ready pending programs for the upcoming frame BEFORE the first draw/blit call,
  // so gl.getProgramParameter(LINK_STATUS) never forces a mid-frame GPU pipeline stall behind earlier draw calls.
  function adoptPending(list) {
    if (!list || !list.length) return;
    for (let i = 0; i < list.length; i++) {
      const pend = list[i];
      if (!pend || pend.done) continue;
      if (pend.idx !== undefined) getProg(pend.idx);
      else if (pend.postMode !== undefined) getPostMode(pend.postMode);
      else if (pend.label === 'rect') ensureProgRect();
      else if (pend.label === 'flat') ensureProgFlat();
      else if (pend.label === 'adaptive') ensureAdProg();
      else if (pend.label === 'ad_peak') ensureAdPeakProg();
      else if (pend.label === 'veil') ensureVeilProg();
    }
  }

  // Speculative idle prewarm uses KHR_parallel_shader_compile for the full plan; without KHR, only the main window
  // on an explicit hardware GPU (confirmed once in detectColdDraws) may prewarm up to 3 glass-priority kinds (11/8/6),
  // then the full variants of short-clip kinds already drawn (nonKhrFollowUp), under genuine requestIdleCallback
  // budget after glass has been seen.
  function canPrewarm() {
    return !!((hasParallelExt() || (hasFenceSync() && typeof requestIdleCallback === 'function')) &&
      shotAt < 0 && !globalThis.__mbrender && !(typeof navigator !== 'undefined' && navigator.webdriver));
  }
  function eligibleForGlassPrewarm(wid) {
    return wid === 0 && prewarmPlan.nonKhrEligible && prewarmPlan.items === GLASS_PREWARM_PLAN && !coldDraws;
  }
  function canAsyncShaders() {
    return !!((hasParallelExt() || hasFenceSync()) &&
      shotAt < 0 && !globalThis.__mbrender && !(typeof navigator !== 'undefined' && navigator.webdriver) &&
      !rendering && refFrameName === null);
  }

  // Software renderers (and slow non-KHR ones, promoted in presentCached) can compile a pipeline on its first draw
  // even after the link fence signals. Only the interactive page participates. No queue of frames or programs
  // survives a yield.
  function canColdDraws() {
    return !hasParallelExt() && hasFenceSync() && canAsyncShaders() && typeof gl.flush === 'function' &&
      typeof gl.deleteSync === 'function' && typeof requestAnimationFrame === 'function' && !gl.isContextLost();
  }
  function makeColdDraws() {
    return { fence: null, started: 0, overdue: false, baseline: false, used: false, failedCanvas: null };
  }
  function detectColdDraws() {
    if (!canColdDraws()) return null;
    try {
      const renderer = H.renderInfo();
      if (typeof renderer === 'string' && SOFTWARE_RENDERER_RE.test(renderer)) return makeColdDraws();
      if (winActive === 0 && prewarmPlan && typeof renderer === 'string' && HARDWARE_RENDERER_RE.test(renderer)) {
        prewarmPlan.nonKhrEligible = true;
      }
    } catch (e) { /* unknown renderer */ }
    return null;
  }

  function coldPaused() {
    return document.hidden || pageAway || pageFrozen || window.closed;
  }

  function endColdTurn(cold) {
    const turn = cold?.turn;
    if (!turn) return;
    cold.turn = null;
    try {
      if (turn.timer !== undefined) clearTimeout(turn.timer);
    } catch (e) { cold.unlocked = true; }
    if (turn.release) turn.release();
    else if (turn.controller) {
      try { turn.controller.abort(); } catch (e) { cold.unlocked = true; }
    } else cold.unlocked = true; // Cannot cancel the outstanding request.
  }

  // One origin-wide turn per private draw. The callback only grants the turn:
  // the existing frame loop still decides what to draw. Bound both queueing
  // and ownership even if the page stops getting animation frames.
  function coldTurnReady(cold, pend) {
    if (cold.unlocked) return true;
    if (cold.turn) return !!cold.turn.release;
    const turn = cold.turn = { pend };
    const giveUp = () => {
      if (cold.turn !== turn) return;
      cold.unlocked = true;
      endColdTurn(cold);
    };
    try {
      const locks = globalThis.navigator?.locks;
      if (!locks?.request) {
        giveUp();
        return true;
      }
      if (typeof AbortController === 'function') turn.controller = new AbortController();
      turn.timer = setTimeout(() => {
        if (!turn.release) giveUp();
      }, SHADER_WAIT_FENCE_MAX_MS);
      locks.request(COLD_DRAW_LOCK, turn.controller ? { signal: turn.controller.signal } : {}, lock => {
        if (cold.turn !== turn) return;
        if (!lock) return giveUp();
        if (coldPaused() || pend.done || mainGl()?.isContextLost()) {
          endColdTurn(cold);
          return;
        }
        // Time spent waiting for other pages must not shorten this draw's deadline.
        const queued = turn.timer;
        turn.timer = undefined;
        try {
          clearTimeout(queued);
          turn.timer = setTimeout(giveUp, SHADER_WAIT_FENCE_MAX_MS);
        } catch (e) {
          return giveUp();
        }
        return new Promise(resolve => { turn.release = resolve; });
      }).catch(giveUp);
      return false;
    } catch (e) {
      giveUp();
      return true;
    }
  }

  function startColdDraw(list, cold) {
    const pend = list.find(needsFirstDraw);
    if (!pend) return false;
    if (!coldTurnReady(cold, pend)) return true;
    const post = pend.postMode !== undefined;
    const vertexOnly = !post && !pend.prepared &&
      (isLiquidSpecKind(pend.kind) || pend.kind === 0 || pend.kind === 1 || pend.kind === 16);
    // Keep real compile/link failures visible. Only the optional draw may fail open.
    try {
      const program = post ? getPostMode(pend.postMode) : getProg(pend.idx, vertexOnly);
      if (gl.isContextLost()) return false;
      try {
        if (program && vao && blCompTex && standTex &&
            drawFirstUse(pend, program, post, vertexOnly) && !gl.isContextLost()) {
          const fence = issueFence();
          if (!fence.failed) {
            fence.draw = true;
            fence.vertexOnly = vertexOnly;
            cold.fence = fence;
            cold.started = performance.now();
            return true;
          }
        }
      } catch (e) { /* draw the frame normally */ }
      coldDraws = null;
      return false;
    } finally {
      if (!cold.fence) endColdTurn(cold);
    }
  }

  function drawFirstUse(pend, program, post, vertexOnly, reuseTarget = false) {
    let dst;
    let owned = true;
    try {
      gl.activeTexture(gl.TEXTURE0);
      if (reuseTarget && !post) {
        if (!prewarmTarget) prewarmTarget = colorTarget(gl.RGBA8, 1, 1, true);
        dst = prewarmTarget;
        if (!dst) return false;
        owned = false;
        gl.bindFramebuffer(gl.FRAMEBUFFER, dst.fb);
      } else {
        dst = colorTarget(post ? gl.RGB10_A2 : gl.RGBA8, 1, 1, true);
        if (!dst) return false;
      }
      gl.bindTexture(gl.TEXTURE_2D, standTex);
      gl.bindTexture(gl.TEXTURE_2D_ARRAY, atlasTex);
      for (let unit = 1; unit <= 5; unit++) {
        gl.activeTexture(gl.TEXTURE0 + unit);
        gl.bindTexture(gl.TEXTURE_2D, standTex);
      }
      gl.bindVertexArray(vao);
      gl.disable(gl.SCISSOR_TEST);
      if (post) {
        gl.disable(gl.BLEND);
        // Contained blur divides by the pixel step in u_c[0].zw; 2D fused blur divides by wsum from u_c[0..4].
        const edge = (pend.postMode === 3 || pend.postMode === 7) ? new Float32Array(36) : null;
        if (pend.postMode === 3) edge.set([0, 1, 1, -1, 0, 0, 1, 1]);
        else if (pend.postMode === 7) { edge[1] = 1; edge[16] = 1; }
        return postPass({ t: standTex, w: 1, h: 1 }, 1, 1, dst, 1, 1, pend.postMode, 1, 1, 0, false, edge);
      }
      gl.enable(gl.BLEND);
      gl.viewport(0, 0, 1, 1);
      const inst = new Float32Array(INST);
      inst.set([0, 0, 1, 1, 0, isLiquidSpecKind(pend.kind) ? 6 : pend.kind, 0, 1, 1, 1, 1, 1]);
      inst.set([0, 0, 1, 1], 16);
      // Another pass may have run since the vertex draw. Keep the generation
      // stale so the first real draw sends the complete frame uniforms.
      if (progNow !== program.p) {
        useGl(program.p);
        progNow = program.p;
      }
      compInst(inst);
      const u = program.u;
      gl.uniform2f(u.u_vp, 1, 1);
      gl.uniform1f(u.u_scale, 1);
      gl.uniform1f(u.u_top, 1);
      // Let the heavier vertex pipelines compile separately from rasterization.
      try {
        if (vertexOnly) gl.enable(gl.RASTERIZER_DISCARD);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
      } finally {
        if (vertexOnly) gl.disable(gl.RASTERIZER_DISCARD);
        gl.activeTexture(gl.TEXTURE6);
        gl.bindTexture(gl.TEXTURE_2D, instTex || standTex);
      }
      return true;
    } finally {
      if (dst && owned) {
        gl.deleteFramebuffer(dst.fb);
        gl.deleteTexture(dst.t);
      }
      unbindPostExtra();
      gl.bindTexture(gl.TEXTURE_2D, null);
      mainState();
    }
  }

  function deferShaderFrame() {
    shaderDeferred = true;
    dirtyWhole = true;
    scheduleShaderWait(winActive, glGen);
    return false;
  }

  function scheduleShaderWait(wid, gen) {
    if (stopped || shaderWaitRaf) return;
    const raf = wid === 0
      ? (typeof requestAnimationFrame === 'function' ? requestAnimationFrame : null)
      : (f) => (wins[wid] && !wins[wid].closed && typeof wins[wid].win.requestAnimationFrame === 'function' ? wins[wid].win.requestAnimationFrame(f) : 0);
    if (!raf) return;
    const id = raf(() => {
      let resumeIdle = false;
      inWin(wid, () => {
        // A delayed callback must not resume a stopped host, replacement context, or newer wait.
        if (stopped || glGen !== gen || shaderWaitRaf !== id) return;
        shaderWaitRaf = 0;
        if (!gl || !lastKept || (gl.isContextLost && gl.isContextLost())) {
          if (wid === 0) endColdTurn(coldDraws);
          shaderWaitStart = 0;
          shaderWaitReadyCount = 0;
          shaderWaitHidden = false;
          shaderDeferred = false;
          resumeIdle = true;
          return;
        }
        if (presentCached(true)) schedulePrewarm();
        if (!shaderWaitRaf && !shaderDeferred) resumeIdle = true;
      });
      if (resumeIdle) resumeDeferredIdlePrewarm();
    });
    shaderWaitRaf = id;
  }

  function armPrewarmStep(wid, gen, delayMs) {
    if (prewarmTimer) return;
    const run = (deadline) => {
      inWin(wid, () => {
        if (glGen !== gen) return;
        prewarmTimer = 0;
        prewarmIsIdle = false;
        stepPrewarm(wid, gen, deadline);
      });
    };
    if (delayMs > 0) {
      if (typeof setTimeout === 'function') {
        prewarmIsIdle = false;
        prewarmTimer = setTimeout(run, delayMs);
      }
    } else if (typeof requestIdleCallback === 'function') {
      prewarmIsIdle = true;
      prewarmTimer = requestIdleCallback(run, { timeout: PREWARM_IDLE_TIMEOUT_MS });
    } else if (typeof setTimeout === 'function') {
      prewarmIsIdle = false;
      prewarmTimer = setTimeout(run, PREWARM_POLL_MS);
    }
  }

  // Paced idle prewarm: strictly at most one program in flight at a time, yielding while the app is actively presenting
  // frames, polling non-blocking completion (COMPLETION_STATUS_KHR or WebGL2 fenceSync) with backoff until completion,
  // then waiting a cooldown gap and an idle slice (requestIdleCallback when available) before starting the next shader.
  function stopNonKhrPrewarm() {
    if (prewarmPlan) prewarmPlan.nonKhrEligible = false;
    if (prewarmInFlight && prewarmInFlight.drawFence) releaseFence(prewarmInFlight.drawFence, true);
    prewarmInFlight = null;
    prewarmPolls = 0;
    dropPrewarmTarget(prewarmTarget, gl);
    resumeDeferredIdlePrewarm(true);
  }
  // Past the glass cap, non-KHR prewarm warms the full variant of each short-clip kind the page already draws
  // (its short program is linked): an outer or smooth clip of a kind already on screen (a menu, popover or
  // clipped scroller) is that kind's likeliest next link. At most one per SHORT_KINDS entry.
  function nonKhrFollowUp() {
    for (const kind of SHORT_KINDS) {
      if (progs[SHORT_INDEX[kind]] && !progs[kind] && !pendingProgs[kind]) return kind;
    }
    return -1;
  }
  function prewarmLeft(nonKhr, limit) {
    return prewarmPlan.cursor < limit || (nonKhr && nonKhrFollowUp() >= 0);
  }
  // A non-KHR run with nothing left to start: free the 1x1 target and let a later present
  // schedule again, so a short-clip kind first drawn after this still gets its follow-up.
  function finishNonKhrPrewarm() {
    dropPrewarmTarget(prewarmTarget, gl);
    prewarmQueued = false;
  }
  function stepPrewarm(wid, gen, deadline) {
    if (stopped || !gl || !prewarmPlan || glGen !== gen || !canPrewarm() || (gl.isContextLost && gl.isContextLost())) {
      cancelPrewarm();
      return;
    }
    const nonKhr = !hasParallelExt();
    if (nonKhr) {
      if (!eligibleForGlassPrewarm(wid)) {
        stopNonKhrPrewarm();
        return;
      }
      if (shaderWaitRaf || shaderDeferred) {
        // Yield without polling while foreground waits on shaders; keep any in-flight link
        // for on-demand adoption and let schedulePrewarm() resume after presentCached() succeeds.
        prewarmQueued = false;
        return;
      }
    } else if (shaderWaitRaf) {
      armPrewarmStep(wid, gen, PREWARM_IDLE_QUIET_MS);
      return;
    }
    const limit = nonKhr ? Math.min(prewarmPlan.items.length, NOKHR_GLASS_PREWARM_LIMIT) : prewarmPlan.items.length;
    if (prewarmInFlight && prewarmInFlight.phase !== 'draw') {
      if (prewarmInFlight.phase === 'drawWait') {
        const df = prewarmInFlight.drawFence;
        let done = false;
        try {
          done = fenceReady(df);
        } catch (e) {
          stopNonKhrPrewarm();
          cancelPrewarm();
          return;
        }
        if (!df || df.failed) {
          stopNonKhrPrewarm();
          return;
        }
        if (!done) {
          if (++prewarmPolls >= PREWARM_MAX_POLLS) {
            stopNonKhrPrewarm();
            return;
          }
          armPrewarmStep(wid, gen, prewarmPolls >= PREWARM_POLL_BACKOFF_AT ? PREWARM_POLL_SLOW_MS : PREWARM_POLL_MS);
          return;
        }
        prewarmInFlight = null;
        prewarmPolls = 0;
        if (prewarmLeft(nonKhr, limit)) {
          prewarmNeedIdle = typeof requestIdleCallback === 'function';
          armPrewarmStep(wid, gen, PREWARM_GAP_MS);
        } else {
          finishNonKhrPrewarm();
        }
        resumeDeferredIdlePrewarm(true);
        return;
      }
      const pend = prewarmInFlight.type === 'kind'
        ? pendingProgs[prewarmInFlight.idx]
        : prewarmInFlight.type === 'post'
        ? pendingPostProgs[prewarmInFlight.mode]
        : (prewarmInFlight.peak ? pendingAdPeak : pendingAd);
      if (pend && pend === prewarmInFlight.pend && !pend.done) {
        let done = false;
        try {
          done = isPendReady(pend);
        } catch (e) {
          stopNonKhrPrewarm();
          cancelPrewarm();
          return;
        }
        if (nonKhr && (!pend.fence || pend.fence.failed)) {
          stopNonKhrPrewarm();
          return;
        }
        if (!done) {
          if (++prewarmPolls >= PREWARM_MAX_POLLS) {
            // An overdue link is still in flight. Leave it for on-demand adoption.
            if (nonKhr) stopNonKhrPrewarm();
            return;
          }
          armPrewarmStep(wid, gen, prewarmPolls >= PREWARM_POLL_BACKOFF_AT ? PREWARM_POLL_SLOW_MS : PREWARM_POLL_MS);
          return;
        }
        // On non-KHR hardware GPUs, follow link completion with a 1x1 offscreen first-use draw
        // in an idle slice to trigger lazy GPU pipeline compilation before first interactive use.
        if (nonKhr && prewarmInFlight.type === 'kind' && !progs[prewarmInFlight.idx]) {
          prewarmInFlight.phase = 'draw';
          prewarmPolls = 0;
          prewarmNeedIdle = typeof requestIdleCallback === 'function';
          armPrewarmStep(wid, gen, 0);
          return;
        }
      } else if (nonKhr && prewarmInFlight.pend?.fence?.failed) {
        // A real draw preempted and saw fence failure; stop speculative continuation.
        stopNonKhrPrewarm();
        return;
      }
      prewarmInFlight = null;
      prewarmPolls = 0;
      if (prewarmLeft(nonKhr, limit)) {
        prewarmNeedIdle = typeof requestIdleCallback === 'function';
        armPrewarmStep(wid, gen, PREWARM_GAP_MS);
      } else if (nonKhr) {
        finishNonKhrPrewarm();
      }
      resumeDeferredIdlePrewarm(true);
      return;
    }
    if (prewarmNeedIdle) {
      prewarmNeedIdle = false;
      if (typeof requestIdleCallback === 'function') {
        armPrewarmStep(wid, gen, 0);
        return;
      }
    }
    const nonKhrRetry = (delayMs) => {
      if ((prewarmPlan.retries = (prewarmPlan.retries || 0) + 1) >= NOKHR_PREWARM_MAX_RETRIES) {
        // Pause until a successful present schedules another bounded attempt.
        prewarmQueued = false;
        prewarmPlan.retries = 0;
        return;
      }
      armPrewarmStep(wid, gen, delayMs);
    };
    if (nonKhr) {
      if (!deadline || typeof deadline.timeRemaining !== 'function') {
        armPrewarmStep(wid, gen, 0);
        return;
      }
      if (coldPaused() || deadline.didTimeout || deadline.timeRemaining() < NOKHR_PREWARM_MIN_BUDGET_MS) {
        nonKhrRetry(PREWARM_DELAY_MS);
        return;
      }
    }
    const now = typeof performance !== 'undefined' && performance.now ? performance.now() : 0;
    // Query once, off the first paint path, even on software drivers advertising KHR.
    if (!nonKhr && !prewarmPlan.checked) {
      try {
        if (SOFTWARE_RENDERER_RE.test(H.renderInfo())) return;
      } catch { return; }
      prewarmPlan.checked = true;
    }
    if (activePointers.size || now < prewarmPlan.wheelUntil) {
      if (nonKhr) nonKhrRetry(PREWARM_DELAY_MS);
      else armPrewarmStep(wid, gen, PREWARM_DELAY_MS);
      return;
    }
    const sincePresent = now - lastPresentAt;
    // An idle slice between animation frames is too early for a speculative fence-backed link.
    if (nonKhr && sincePresent < PREWARM_DELAY_MS) {
      nonKhrRetry(Math.ceil(PREWARM_DELAY_MS - Math.max(0, sincePresent)));
      return;
    }
    if (!nonKhr && sincePresent > 0 && sincePresent < PREWARM_IDLE_QUIET_MS) {
      armPrewarmStep(wid, gen, Math.ceil(PREWARM_IDLE_QUIET_MS - sincePresent));
      return;
    }
    if (nonKhr && prewarmInFlight && prewarmInFlight.phase === 'draw') {
      if (rendering) {
        nonKhrRetry(PREWARM_DELAY_MS);
        return;
      }
      const { idx, pend } = prewarmInFlight;
      if (progs[idx] || !pendingProgs[idx] || pendingProgs[idx] !== pend) {
        prewarmInFlight = null;
        prewarmPolls = 0;
        if (prewarmLeft(nonKhr, limit)) {
          prewarmNeedIdle = typeof requestIdleCallback === 'function';
          armPrewarmStep(wid, gen, PREWARM_GAP_MS);
        } else {
          finishNonKhrPrewarm();
        }
        resumeDeferredIdlePrewarm(true);
        return;
      }
      try {
        const program = getProg(idx);
        if (!gl || gl.isContextLost()) {
          stopNonKhrPrewarm();
          return;
        }
        if (program && vao && blCompTex && standTex &&
            drawFirstUse(pend, program, false, false, true) && !gl.isContextLost()) {
          const fence = issueFence();
          if (!fence.failed && fence.sync) {
            prewarmInFlight.phase = 'drawWait';
            prewarmInFlight.drawFence = fence;
            prewarmPolls = 0;
            prewarmPlan.retries = 0;
            armPrewarmStep(wid, gen, PREWARM_POLL_MS);
            return;
          }
        }
      } catch (e) { /* fail-open: never interrupt foreground rendering */ }
      stopNonKhrPrewarm();
      return;
    }
    // Flush the command buffer after a KHR idle link so the GPU process starts
    // compiling immediately instead of waiting for the first COMPLETION_STATUS_KHR poll.
    const flushKhrPrewarm = () => {
      if (!nonKhr && typeof gl.flush === 'function') {
        try { gl.flush(); } catch (e) { /* leave the link for on-demand adoption */ }
      }
    };
    for (;;) {
      const followUp = prewarmPlan.cursor < limit ? -1 : nonKhr ? nonKhrFollowUp() : -1;
      if (prewarmPlan.cursor >= limit && followUp < 0) break;
      const item = followUp >= 0 ? { type: 'kind', idx: followUp } : prewarmPlan.items[prewarmPlan.cursor++];
      if (item.type === 'kind') {
        // Give the full box the first slot only after a plain box draw and
        // before either full variant has started. Otherwise keep kind 0 first.
        let idx = item.idx;
        if (followUp < 0 && idx === 16 && (!progs[PLAIN_BOX] || progs[0] || pendingProgs[0] || progs[16] || pendingProgs[16])) idx = 0;
        if (progs[idx] || pendingProgs[idx]) continue;
        const pend = startProg(idx);
        pendingProgs[idx] = pend;
        if (nonKhr) {
          attachFence([pend]);
          if (!pend.fence || pend.fence.failed || !pend.fence.sync) {
            stopNonKhrPrewarm();
            return;
          }
          prewarmPlan.retries = 0;
        } else {
          flushKhrPrewarm();
        }
        prewarmInFlight = { type: 'kind', idx, pend };
        prewarmPolls = 0;
        armPrewarmStep(wid, gen, PREWARM_POLL_MS);
        return;
      } else if (item.type === 'post') {
        if (postProgs[item.mode] || pendingPostProgs[item.mode]) continue;
        const pend = startPostMode(item.mode);
        pendingPostProgs[item.mode] = pend;
        flushKhrPrewarm();
        prewarmInFlight = { type: 'post', mode: item.mode, pend };
        prewarmPolls = 0;
        armPrewarmStep(wid, gen, PREWARM_POLL_MS);
        return;
      } else {
        if (item.peak ? (adPeakProg || pendingAdPeak) : (adProg || pendingAd)) continue;
        const pend = item.peak
          ? (pendingAdPeak = startLink(ensurePvs(), AD_PEAK_FS, 'ad_peak'))
          : (pendingAd = startLink(ensurePvs(), AD_FS, 'adaptive'));
        flushKhrPrewarm();
        prewarmInFlight = { type: 'ad', peak: item.peak, pend };
        prewarmPolls = 0;
        armPrewarmStep(wid, gen, PREWARM_POLL_MS);
        return;
      }
    }
    if (nonKhr) finishNonKhrPrewarm();
  }

  // A successful present can resume a paused plan. Keep only one program in flight.
  function schedulePrewarm() {
    if (stopped || !presentedOnce || !prewarmPlan || prewarmQueued || !canPrewarm()) return;
    if (!hasParallelExt() && (!eligibleForGlassPrewarm(winActive) || shaderWaitRaf || shaderDeferred || (prewarmPlan.cursor >= NOKHR_GLASS_PREWARM_LIMIT && !prewarmInFlight && nonKhrFollowUp() < 0))) return;
    prewarmQueued = true;
    armPrewarmStep(winActive, glGen, PREWARM_DELAY_MS);
  }

  let progCur = null;
  function setImgMips(m) {
    if (progCur && progCur.u.u_img_mips) gl.uniform1i(progCur.u.u_img_mips, m > 0 ? m : 1);
  }
  function mipCount(w, h) {
    let m = Math.max(w, h) | 0, c = 1;
    while (m > 1 && c < 16) { m >>= 1; c++; }
    return c;
  }
  // Keep cut in canvas coordinates. Only a level-zero child draw has a local GL origin.
  function blurBottom() {
    return cutOn && target && blPy && target === blPy[0].fb ? cut[1] : 0;
  }
  function drawingBlurLayer() {
    return target != null && (blFb.includes(target) || (blPy && target === blPy[0].fb)) ? 1 : 0;
  }
  function useProg(idx) {
    const k = getProg(idx);
    if (!k) return;
    progCur = k;
    const needAll = k.gen !== progGen;
    const needAdCur = Boolean(k.u.u_ad_cur) && k.adCurSent !== adCurMask;
    if (progNow === k.p && !needAll && !needAdCur) return;
    if (progNow !== k.p) {
      progNow = k.p;
      useGl(k.p);
    }
    if (!needAll) {
      if (needAdCur) {
        k.adCurSent = adCurMask;
        gl.uniform1i(k.u.u_ad_cur, adCurMask);
      }
      return;
    }
    k.gen = progGen;
    const u = k.u;
    // The framebuffer's rounded size may not be exactly cssW*dpr. Mapping to cssW would stretch its pixels by that
    // remainder, sampling glyphs between atlas texels. A point must cover exactly dpr pixels, including at 125% zoom.
    const rw = rtW(), rh = rtH(), rs = rtScale();
    if (u.u_vp) gl.uniform2f(u.u_vp, lensVpW > 0 ? lensVpW : rw / rs, lensVpH > 0 ? lensVpH : rh / rs);
    if (u.u_origin) gl.uniform2f(u.u_origin, lensOx, lensOy);
    if (u.u_scale) gl.uniform1f(u.u_scale, rs);
    if (u.u_blur_layer) gl.uniform1i(u.u_blur_layer, drawingBlurLayer());
    if (u.u_gamut) {
      const gf0 = surfaceGamutP3 ? 1.0 : 0.0;
      gl.uniform1f(u.u_gamut, gf0);
      k.gamutSent = gf0;
    }
    if (u.u_top) gl.uniform1f(u.u_top, lensPh > 0 ? lensPh : rh - blurBottom());
    if (u.u_map) gl.uniform4fv(u.u_map, gmap);
    if (u.u_uvc) gl.uniform4fv(u.u_uvc, guvc);
    if (u.u_gb) gl.uniform4fv(u.u_gb, ggb);
    if (u.u_shape) gl.uniform4fv(u.u_shape, gshape);
    if (u.u_rad) gl.uniform4fv(u.u_rad, grad);
    if (u.u_n) gl.uniform1i(u.u_n, gn);
    if (u.u_through) gl.uniform1f(u.u_through, gthrough);
    if (u.u_glight) gl.uniform2f(u.u_glight, Math.cos(glassLightAngle), Math.sin(glassLightAngle));
    if (u.u_ad_box) gl.uniform4fv(u.u_ad_box, gadBox);
    if (u.u_ad_n) gl.uniform1i(u.u_ad_n, gadN);
    if (u.u_ad_cur) {
      k.adCurSent = adCurMask;
      gl.uniform1i(u.u_ad_cur, adCurMask);
    }
  }

  // The glyphs' atlas in context `g`, `pages` pages ATLAS square: a texture array however many, as the shader takes it;
  // null where the context could not make it.
  // The atlas's texture of `pages` pages in `g`, or null where GL could not make it (out of memory, the context lost).
  // Its storage is immutable (texStorage3D): this is the one place the atlas's memory is taken, so the one place GL's
  // errors are read for it (each read a synchronous GPU round trip on WebGL2: never as glyphs are put, putGlyph).
  // While a window has no atlas (atlasMake refused), it is tried again on a timer as well as at the next put
  // (atlasAgain): no put may come, and a popup opened with none would show none of the glyphs the page already has.
  let atlasAgainTimer = 0;
  function atlasWatch() {
    if (atlasAgainTimer || typeof setTimeout !== 'function') return;
    atlasAgainTimer = setTimeout(() => {
      atlasAgainTimer = 0;
      atlasAgain();
    }, ATLAS_AGAIN_MS);
  }
  function atlasMake(g, pages) {
    glDrainError(g);  // (another's error before it not taken for its own)
    const t = g.createTexture();
    if (!t) return null;
    g.bindTexture(g.TEXTURE_2D_ARRAY, t);
    g.texStorage3D(g.TEXTURE_2D_ARRAY, 1, g.RGBA8, ATLAS, ATLAS, Math.max(1, pages));
    let bad = g.isContextLost() === true;
    for (let i = 0; i < 8 && !bad; i++) {
      const e = g.getError();
      if (typeof e !== 'number' || e === g.NO_ERROR) break;
      bad = true;
    }
    if (bad) {
      g.deleteTexture(t);
      glDrainError(g);
      atlasWatch();
      return null;
    }
    g.texParameteri(g.TEXTURE_2D_ARRAY, g.TEXTURE_MIN_FILTER, g.LINEAR);
    g.texParameteri(g.TEXTURE_2D_ARRAY, g.TEXTURE_MAG_FILTER, g.LINEAR);
    g.texParameteri(g.TEXTURE_2D_ARRAY, g.TEXTURE_WRAP_S, g.CLAMP_TO_EDGE);
    g.texParameteri(g.TEXTURE_2D_ARRAY, g.TEXTURE_WRAP_T, g.CLAMP_TO_EDGE);
    return t;
  }

  function setupGL() {
    // with alpha: native views (below) show through the holes the app paints (kind 9), and default-FB glass blits to RGBA8
    gl = surfaceOf(canvas).getContext('webgl2', { premultipliedAlpha: true, antialias: false, alpha: true });
    if (!gl) {
      throw new Error('WebGL2 is required to run this application.');
    }
    resetPendingState();
    extParallel = gl.getExtension('KHR_parallel_shader_compile');
    prewarmPlan = { items: PREWARM_PLAN, cursor: 0, checked: false, wheelUntil: 0 };
    // (as many layers as the context's arrays take, asked once before any shader compile queues behind it)
    atlasLayersMost = gl.getParameter(gl.MAX_ARRAY_TEXTURE_LAYERS) | 0 || 256;
    cv = null;
    cv2 = null;
    cvOk = false;
    shiftHas = false;
    progs = new Array(PROGRAM_COUNT).fill(null);
    postProgs = new Array(POST_MODES + 1).fill(null);
    progsAll = false;
    progFlat = null;
    ufVp = null;
    ufVpW = -1;
    ufVpH = -1;
    progRect = null;
    urVp = urScale = urTop = urBlur = null;
    adProg = null;
    adPeakProg = null;
    pvs = null;
    prog = null;
    progCur = null;
    U = {};
    ADU = {};
    ADPU = {};
    vs = compileRaw(gl.VERTEX_SHADER, VS);
    // Start only the two tiny fast-path programs at context creation so resize() and Frame 1 never stall behind
    // speculative heavy compiles; Frame 1's startNeeded() compiles only what Frame 1 actually draws in parallel.
    pendingRect = startLink(vs, FS_RECT, 'rect');
    pendingFlat = startLink(vs, FS_FLAT, 'flat');
    // (the bare words' state pass and its textures the old context's: made again as bare words first come)
    veil = makeVeil();
    progGen++;
    progNow = null;
    glassLost();
    glBound = null;
    maxTex2d = gl.getParameter(gl.MAX_TEXTURE_SIZE) | 0 || 2048;
    vao = gl.createVertexArray();
    gl.bindVertexArray(vao);
    // the quad's six vertices, the two triangles each instance is drawn as: corner x, y and the vertex's number
    quadBuf = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([0, 0, 0, 1, 0, 1, 0, 1, 2, 0, 1, 3, 1, 0, 4, 1, 1, 5]), gl.STATIC_DRAW);
    gl.enableVertexAttribArray(0);
    gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 12, 0);
    gl.vertexAttribDivisor(0, 0);
    // (instances: instance layout rect, p, color, c2, its square cut, pad, its rounded rect's corners' radii, how
    // smooth, how it is turned, a box's corners' radii, the second rounded rect's rect, corners' radii and how smooth,
    // how it fades down and across, its rounded rect's rect: a texel each, instTex made as the first frame is uploaded;
    // a blur layer's composite one instance of blCompTex, so instTex is written once a frame)
    instTex = null;
    instTexRows = 0;
    blCompTex = instTexMake(16, 1);
    gl.activeTexture(gl.TEXTURE0);
    atlasTex = atlasMake(gl, atlasPagesN);
    // (what stands in a sampler2D unit nothing is bound to: an instance with no picture, 1 texel, clear as WebGL
    // makes a texture's storage)
    standTex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, standTex);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 1, 1);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
    wgpuGamutApplied = false;
    glGamutApplied = false;
    surfaceGamutP3 = 0;
    applyCurrentWinColorGamut();
  }

  // ---- glass (packages/ui/src/glass.pion) ----
  // When the instances reach a run of glass (slot 20 negative: the capture it shares), what is drawn so far under it
  // (its rects with room for the blur round them) is copied out of the target, halved down to where the blur is a
  // few texels wide (dual Kawase's downsample, at most 1/8), blurred there by a Gaussian of what deviation is left,
  // and kept in an LRU slot (GLASS_SLOTS) so frames with unchanged content under the glass reuse the blur with zero passes.
  let lv = null, lvW = 0, lvH = 0, bdTex = null;
  let lensLv = null, lensW = 0, lensH = 0, lensOx = 0, lensOy = 0, lensVpW = 0, lensVpH = 0, lensPh = 0;
  const BLUR_LAYERS = 4;
  // Bound the lookahead to a small batch of plain fills and its end marker.
  // A nested layer or capture could reuse the pyramid before this layer ends.
  const DIRECT_BLUR_CHILDREN = 8;
  // As far ahead as a layer outside the cut is looked through: a control and its words.
  const CULLED_LAYER_CHILDREN = 64;
  function simpleBlurLayer(start, n) {
    const last = Math.min(n - 1, start + DIRECT_BLUR_CHILDREN + 1);
    for (let i = start + 1; i <= last; i++) {
      const kind = Math.round(f32[i * INST + 5]);
      if (kind === 15) return i > start + 1;
      if (kind !== 0 || f32[i * INST + 20] !== 0) return false;
    }
    return false;
  }
  // A reversed clip excludes every fragment, even inside the blur margin.
  // Leave projected markers and the all-zero clip on the normal path.
  function clippedLayerMarker(b) {
    if (!(f32[b + 18] < f32[b + 16] || f32[b + 19] < f32[b + 17])) return false;
    for (let j = 16; j < 20; j++) if (!Number.isFinite(f32[b + j])) return false;
    for (let j = 40; j < INST; j++) if (f32[b + j] !== 0) return false;
    return true;
  }
  // Only a short, self-contained run of shapes. A nested layer, texture or
  // capture may have work outside its composite, so leave those to drawFrame.
  function plainLayerEnd(start, n, cull = false) {
    const last = Math.min(n - 1, start + (cull ? CULLED_LAYER_CHILDREN : DIRECT_BLUR_CHILDREN) + 1);
    for (let i = start + 1; i <= last; i++) {
      const b = i * INST, kind = Math.round(f32[b + 5]);
      if (kind === 15) {
        // Only culling skips the composite itself. Reuse still applies all
        // current clips and fades, even when they extend beyond the opening.
        // The rounded cut (60-63) only takes away from it.
        if (cull) {
          for (let j = 40; j < 60; j++) if (f32[b + j] !== 0) return -1;
        }
        return i;
      }
      // (one not drawn at all may hold words, shapes and gradients too: they draw nowhere but in the layer)
      const plain = kind === 0 || kind === 2 || (cull && (kind === 1 || kind === 3 || kind === 11 || kind === 16));
      if (!plain || f32[b + 20] !== 0) return -1;
    }
    return -1;
  }
  let blTex = [null, null, null, null], blFb = [null, null, null, null], blW = 0, blH = 0;
  let blPy = null, blPyW = 0, blPyH = 0;
  // Only the last writer owns the shared pyramid. Keep a bounded snapshot of
  // the inputs, never a second texture. The closing marker is applied live.
  let blPyCache = null;
  function plainBlurBits(start, last) {
    if (last <= start + 1) return null;
    for (let i = start + 1; i < last; i++) {
      const b = i * INST;
      // Kinds 0 and 2 use only instance data without adaptive ink or rotation.
      if ((f32[b + 5] !== 0 && f32[b + 5] !== 2) || f32[b + 23] !== 0 || f32[b + 32] !== 0 || f32[b + 35] !== 0) return null;
    }
    return new Uint32Array(f32.buffer, f32.byteOffset + (start + 1) * INST * 4, (last - start - 1) * INST);
  }
  function blurBitsShiftEq(prevBits, curBits, dpx, dpy, sc) {
    const dx = dpx / sc, dy = dpy / sc;
    const sf = Math.fround(sc);
    if (prevBits.length !== curBits.length || (curBits.length % INST) !== 0) return false;
    const prevF = new Float32Array(prevBits.buffer, prevBits.byteOffset, prevBits.length);
    const curF = new Float32Array(curBits.buffer, curBits.byteOffset, curBits.length);
    const eps = 1e-4;
    for (let off = 0; off < curBits.length; off += INST) {
      const uRclip1On = curF[off + 60] !== 0 || curF[off + 61] !== 0 || curF[off + 62] !== 0 || curF[off + 63] !== 0;
      const sRclip1On = prevF[off + 60] !== 0 || prevF[off + 61] !== 0 || prevF[off + 62] !== 0 || prevF[off + 63] !== 0;
      const uRclip2On = curF[off + 44] !== 0 || curF[off + 45] !== 0 || curF[off + 46] !== 0 || curF[off + 47] !== 0;
      const sRclip2On = prevF[off + 44] !== 0 || prevF[off + 45] !== 0 || prevF[off + 46] !== 0 || prevF[off + 47] !== 0;
      if (uRclip1On !== sRclip1On || uRclip2On !== sRclip2On) return false;
      for (let j = 0; j < INST; j++) {
        const p = prevF[off + j], c = curF[off + j];
        if (Number.isNaN(p) || Number.isNaN(c)) return false;
        if (j === 0) {
          if (!(Math.abs(c - (p + dx)) <= eps)) return false;
        } else if (j === 1) {
          if (!(Math.abs(c - (p + dy)) <= eps)) return false;
        } else if (j >= 16 && j <= 19) {
          const d = (j & 1) ? dy : dx;
          if (Math.abs(p) >= 1e8) {
            if (curBits[off + j] !== prevBits[off + j]) return false;
          } else {
            if (!(Math.abs(c - (p + d)) <= eps)) return false;
            const dp = (j & 1) ? dpy : dpx;
            const ps = p * sc, cs = c * sc;
            const lo = j < 18;
            const roundEdge = lo ? Math.ceil : Math.floor;
            if (roundEdge(cs - 0.5) - roundEdge(ps - 0.5) !== dp) return false;
            // At a pixel center, shader float division can round onto the edge.
            const n0 = Math.round(ps - 0.5);
            if (Math.abs(ps - (n0 + 0.5)) < 1e-3 ||
                Math.abs(cs - (Math.floor(cs) + 0.5)) < 1e-3) {
              for (let t = -1; t <= 1; t++) {
                const before = Math.fround((n0 + t + 0.5) / sf);
                const after = Math.fround((n0 + dp + t + 0.5) / sf);
                if ((lo ? before >= p : before <= p) !== (lo ? after >= c : after <= c)) return false;
              }
            }
          }
        } else if (j >= 40 && j <= 43) {
          const d = (j & 1) ? dy : dx;
          if (uRclip2On) {
            if (Math.abs(p) >= 1e8) {
              if (curBits[off + j] !== prevBits[off + j]) return false;
            } else if (!(Math.abs(c - (p + d)) <= eps)) {
              return false;
            }
          } else if (curBits[off + j] !== prevBits[off + j] && !(Math.abs(c - (p + d)) <= eps)) {
            return false;
          }
        } else if (j >= 60 && j <= 63) {
          if (uRclip1On) {
            const d = (j & 1) ? dy : dx;
            if (Math.abs(p) >= 1e8) {
              if (curBits[off + j] !== prevBits[off + j]) return false;
            } else if (!(Math.abs(c - (p + d)) <= eps)) {
              return false;
            }
          }
        } else if (j === 33 || j === 34) {
          const d = j === 33 ? dx : dy;
          if (curBits[off + j] !== prevBits[off + j] && !(Math.abs(c - (p + d)) <= eps)) return false;
        } else if (j === 52 || j === 54 || j === 56 || j === 58) {
          const d = (j === 56 || j === 58) ? dx : dy;
          if (curF[off + j + 1] !== 0 || prevF[off + j + 1] !== 0) {
            if (!(Math.abs(c - (p + d)) <= eps)) return false;
          } else if (curBits[off + j] !== prevBits[off + j]) {
            return false;
          }
        } else if (curBits[off + j] !== prevBits[off + j]) {
          return false;
        }
      }
    }
    return true;
  }
  function matchesBlur(L, tw, th, sc) {
    const c = blPyCache;
    if (!c || c.gamutP3 !== (surfaceGamutP3 ? 1 : 0) || c.tw !== tw || c.th !== th || c.sc !== sc || c.sigma !== L.sigma ||
        c.w !== L.w || c.h !== L.h ||
        c.blPyW !== blPyW || c.blPyH !== blPyH || !blPy?.[c.k]?.t ||
        c.k !== blurDownsamplePlan(L.sigma * sc, 3, false).k || c.bits.length !== L.bits.length) return false;
    if (c.px0 === L.px0 && c.py0 === L.py0 && c.pb0 === L.pb0) {
      for (let i = 0; i < c.bits.length; i++) if (c.bits[i] !== L.bits[i]) return false;
      return !webglIsLost();
    }
    if (H.env('INVAR_BLUR_SHIFT') === '0' || !(sc > 0)) return false;
    const dpx = L.px0 - c.px0, dpy = L.py0 - c.py0, dpb = L.pb0 - c.pb0;
    if (dpb !== -dpy) return false;
    return blurBitsShiftEq(c.bits, L.bits, dpx, dpy, sc) && !webglIsLost();
  }
  let maxTex2d = 2048;
  // A texture of RGBA32F texels w x h fetched exactly (NEAREST, one level), made on unit 6 and left bound there.
  function instTexMake(w, h) {
    const t = gl.createTexture();
    gl.activeTexture(gl.TEXTURE6);
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA32F, w, h);
    return t;
  }
  // the program bound (useGl), and each main program's u_base_inst and what it was last set to (setBaseInst)
  const instLocs = new WeakMap();
  function useGl(p) {
    gl.useProgram(p);
    glBound = p;
  }
  // The first instance the draws that follow begin at, set on the program bound whichever it is (drawBanded binds
  // progFlat leaving progNow as it was): WebGL2 has no base instance. A program first drawn with has u_inst set too.
  function setBaseInst(first) {
    const p = glBound;
    if (!p) return;
    let e = instLocs.get(p);
    if (!e) {
      const ui = gl.getUniformLocation(p, 'u_inst');
      if (ui) gl.uniform1i(ui, 6);
      e = { loc: gl.getUniformLocation(p, 'u_base_inst'), sent: -1 };
      instLocs.set(p, e);
    }
    if (e.loc && e.sent !== first) {
      gl.uniform1i(e.loc, first);
      e.sent = first;
    }
  }
  // One instance `inst` (INST numbers) to be drawn alone: written into blCompTex, bound on unit 6 in instTex's place
  // (put back by the caller once drawn), the program bound drawing from its start.
  function compInst(inst) {
    gl.activeTexture(gl.TEXTURE6);
    gl.bindTexture(gl.TEXTURE_2D, blCompTex);
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 16, 1, gl.RGBA, gl.FLOAT, inst, 0);
    setBaseInst(0);
  }
  const blComp = new Float32Array(INST);
  function ensureBlurPy(w, h) {
    if (blPy && blPyW >= w && blPyH >= h) return;
    blPyCache = null;
    if (blPy && gl) for (const l of blPy) { gl.deleteTexture(l.t); gl.deleteFramebuffer(l.fb); }
    blPyW = Math.min(Math.max(rtW(), w), Math.ceil(Math.max(w, blPyW) / 256) * 256);
    blPyH = Math.min(Math.max(rtH(), h), Math.ceil(Math.max(h, blPyH) / 256) * 256);
    blPy = [];
    for (let j = 0; j < 4; j++) blPy.push(levelTex(gl.RGBA8, (blPyW + (1 << j) - 1) >> j, (blPyH + (1 << j) - 1) >> j));
    blPy.push(levelTex(gl.RGBA8, blPyW, blPyH));
    for (let j = 1; j < 4; j++) blPy.push(levelTex(gl.RGBA8, blPy[j].w, blPy[j].h));
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
  }
  function blPyScratch(j) {
    return j > 0 ? blPy[4 + j] : blPy[4];
  }
  function ensureBlurLayer(depth, tw, th) {
    if (blW !== tw || blH !== th) {
      if (gl) {
        for (let j = 0; j < BLUR_LAYERS; j++) {
          if (blTex[j]) { gl.deleteTexture(blTex[j]); blTex[j] = null; }
          if (blFb[j]) { gl.deleteFramebuffer(blFb[j]); blFb[j] = null; }
        }
      } else {
        blTex = [null, null, null, null];
        blFb = [null, null, null, null];
      }
      blW = tw; blH = th;
    }
    if (!blTex[depth]) {
      const t = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, t);
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, Math.max(1, tw), Math.max(1, th));
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      const fb = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
      blTex[depth] = t;
      blFb[depth] = fb;
    }
  }
  let glassSlots = makeGlassSlots(), glassSlotsClock = 0;
  // (what is under the capture now, underTake's: the instances it reaches, by index into f32, and the rows of shapes'
  // pieces those of them that are shapes read, [first, end) pairs, in that order; underNowN the floats of both, as a
  // slot keeps a copy of them (slotKeep) and compares the frame's with it where they are, in f32 (slotSame))
  let underIdx = new Int32Array(256), underRows = new Int32Array(64);
  const underDep = [0, 0, 0, 0];
  let underNowN = 0, underPicked = 0, underRowsN = 0;
  // (grabOf's shapes, corners and contained edge, and blurGlass's pass parameters: one each, filled again each time;
  // a slot keeps a copy of a grab's, slotKeep)
  const grabShape = new Float32Array(32), grabRad = new Float32Array(32), grabEdge = new Float32Array(36);
  const blurParams = new Float32Array(36);
  // (how many frames have been drawn, glassIdleTick, and the last each slot was shown in: one not shown for GLASS_IDLE
  // frames let go of while other glass stays)
  let glassFrameSeq = 0;
  const gmap = new Float32Array(4), guvc = new Float32Array(4), ggb = new Float32Array(4);
  const gshape = new Float32Array(32), grad = new Float32Array(32);
  let gn = 0, gthrough = 0, curClearBg = false;
  function levelTex(format, w, h) {
    const t = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texStorage2D(gl.TEXTURE_2D, 1, format, Math.max(1, w), Math.max(1, h));
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    const fb = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
    return { t, fb, w: Math.max(1, w), h: Math.max(1, h), format };
  }
  const GLASS_IDLE = 180;
  const MB_X4_SG = 1.5, MB_BLUR_2D_SG = 3.5, MB_BLUR_2D_PX = 32768, MB_BLUR_7X7_SG = 1.45;
  const AD_MAX = 16, AD_PEAK_W = 32, AD_SETTLE_SEC = 0.42, AD_MATCH_DIST = 64.0;
  const VEIL_MAX = 32, VEIL_TAU = 0.09, VEIL_SETTLE_SEC = 0.5;
  // Settling ends by time alone (AD_SETTLE_SEC, VEIL_SETTLE_SEC), as on D3D11: never by reading the state back. On
  // WebGL2 gl.getBufferSubData (a PBO read back, even after its fenceSync is SIGNALED) and gl.getError are synchronous
  // round trips to the GPU process (CommandBufferHelper::Finish): each stalled the main thread for 100 ms to 1 s.
  function makeAdSlots() {
    const arr = [];
    for (let i = 0; i < AD_MAX; i++) arr.push({ active: false, cx: 0, cy: 0, hx: 0, hy: 0, isDark: 0, isInverting: 0, through: 0, tintA: 0, lastBd: null, settleLeft: 0, updatedSerial: 0, seenSerial: 0 });
    return arr;
  }
  let adProg = null, ADU = {}, adPeakProg = null, ADPU = {};
  let adTex = [null, null], adFb = [null, null], adPeakTex = null, adPeakFb = null, adCur = 0;
  let adSlots = makeAdSlots(), adLastTime = 0, adFrameSerial = 0, adSettling = false, adRaf = 0;
  let adCurDt = 0, adMode = 1;
  // (a frame drawn again from the one kept, scheduleAdRaf, or one the app told unchanged (adToldSame), with no
  // stream's frame shown since the last drawn: what is behind the glass is what it was, though a capture over a stream
  // (never kept, unstableUnder) is blurred again; that is no change of backdrop, or settling over a still stream would
  // never end. streamShows: H.streamShow's and H.streamClose's count)
  let adStreamsSeen = 0, adSameAgain = false, adToldSame = false;
  // ---- bare adaptive words' state over time (packages/ui glass.pion bare_text_who): a slot each, its texel in veil.tex
  // (VEIL_FS), which side of grey their one ink is on eased (tau 90 ms) as what is behind them changes, not flipped
  function makeVeil() {
    const slots = [];
    for (let i = 0; i < VEIL_MAX; i++) slots.push({ who: 0, isNew: false, seen: 0, updated: 0, settleLeft: 0, cx: 0, cy: 0, hx: 0, hy: 0 });
    return { prog: null, pending: null, U: {}, tex: [null, null], fb: [null, null], cur: 0, slots };
  }
  let veil = makeVeil();
  function veilForget() {
    for (const v of veil.slots) Object.assign(v, { who: 0, isNew: false, seen: 0, updated: 0, settleLeft: 0 });
  }
  function ensureVeilTex() {
    if (veil.tex[0]) return;
    for (let i = 0; i < 2; i++) {
      const t = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, t);
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, VEIL_MAX, 1);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
      const fb = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
      gl.disable(gl.SCISSOR_TEST);
      gl.clearColor(0, 0, 0, 0);
      gl.clear(gl.COLOR_BUFFER_BIT);
      veil.tex[i] = t; veil.fb[i] = fb;
    }
    veil.cur = 0;
  }
  // (made as bare words first come)
  function ensureVeilProg() {
    if (veil.prog) return;
    const pend = veil.pending;
    veil.pending = null;
    const p = finishLink(pend || startLink(ensurePvs(), VEIL_FS, 'veil'));
    if (!p) return;
    veil.prog = p;
    for (const n of ['u_bd', 'u_prev', 'u_map', 'u_uvc', 'u_box', 'u_ink', 'u_param']) veil.U[n] = gl.getUniformLocation(p, n);
  }
  // (each bare word's whose (slot 6, above 0) given its slot in its place, -(slot + 1), a slot new cleared: no state
  // till its pass, VEIL_FS)
  function veilAssign(n, serial) {
    if (adMode < 0) return;
    // (read only: each its slot where it has one, as the frame on screen drew it, none made, none marked seen)
    if (adMode === 0) {
      for (let i = 0; i < n; i++) {
        const a = i * INST;
        if (f32[a + 23] >= 0) continue;
        const kind = Math.round(f32[a + 5]);
        if ((kind !== 2 && kind !== 7) || !(f32[a + 6] > 0)) continue;
        const sl = veil.slots.findIndex((v) => v.who === f32[a + 6]);
        if (sl >= 0) {
          f32[a + 6] = -(sl + 1);
          uploadedFor = -1;
        }
      }
      return;
    }
    let any = false;
    for (let i = 0; i < n; i++) {
      const a = i * INST;
      if (f32[a + 23] >= 0) continue;
      const kind = Math.round(f32[a + 5]);
      if ((kind !== 2 && kind !== 7) || f32[a + 6] === 0) continue;
      if (f32[a + 6] < 0) {
        const sl = Math.round(-f32[a + 6]) - 1;
        if (sl >= 0 && sl < VEIL_MAX) veil.slots[sl].seen = serial;
        continue;
      }
      any = true;
      const who = f32[a + 6];
      let sl = veil.slots.findIndex((v) => v.who === who);
      if (sl < 0) {
        let oldest = Infinity;
        for (let k = 0; k < VEIL_MAX; k++) {
          const v = veil.slots[k];
          if (v.who === 0) { sl = k; break; }
          if (v.seen !== serial && v.seen < oldest) { oldest = v.seen; sl = k; }
        }
        if (sl < 0) continue;
        Object.assign(veil.slots[sl], { who, isNew: true, seen: 0, updated: 0, settleLeft: 0 });
      }
      veil.slots[sl].seen = serial;
      f32[a + 6] = -(sl + 1);
      // (f32 written: what the GPU holds of it is not this any more, frameUpload)
      uploadedFor = -1;
    }
    if (any && !isWgpuActive()) {
      if (!veil.prog && !veil.pending) veil.pending = startLink(ensurePvs(), VEIL_FS, 'veil');
      ensureVeilTex();
    }
  }
  // The state of the bare words that come after the glass run starting at `start` (till the next glass),
  // seen through its capture (bdTex, as gmap and guvc place it), eased by dt: once a frame each, their frames asked for
  // while what is behind them moved lately or they are new.
  function veilRunUpdates(start, end, count, backdropChanged, dt, serial, donorOf = null) {
    if (adMode <= 0 || !bdTex || !veil.tex[0]) return;
    const tid = f32[start * INST + 20];
    let ran = false, past = false;
    for (let i = end; i < count; i++) {
      const b = i * INST;
      const bk = Math.round(f32[b + 5]);
      if ((bk === 5 || bk === 6) && f32[b + 20] < 0 && f32[b + 20] !== tid) {
        // (past the next glass: only the words this capture serves as their donor, computeDonorPlan)
        if (!donorOf) break;
        past = true;
        continue;
      }
      if (bk !== 7 || f32[b + 23] >= 0 || f32[b + 6] >= 0) continue;
      // (words a donor serves eased through its capture, as they are inked: not through the glass they follow, whose
      // capture leaves them out, grabOf)
      const served = donorOf ? donorOf[i] : 0;
      if (past ? served !== (tid | 0) : served < 0) continue;
      const sl = Math.round(-f32[b + 6]) - 1;
      if (sl < 0 || sl >= VEIL_MAX) continue;
      const v = veil.slots[sl];
      if (v.updated === serial) continue;
      if (!ran) {
        if (!veil.prog) {
          ensureVeilProg();
          if (!veil.prog) return;
        }
        gl.disable(gl.BLEND);
        gl.disable(gl.SCISSOR_TEST);
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, veil.fb[veil.cur]);
        gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, veil.fb[1 - veil.cur]);
        gl.blitFramebuffer(0, 0, VEIL_MAX, 1, 0, 0, VEIL_MAX, 1, gl.COLOR_BUFFER_BIT, gl.NEAREST);
        gl.bindFramebuffer(gl.FRAMEBUFFER, veil.fb[1 - veil.cur]);
        gl.viewport(0, 0, VEIL_MAX, 1);
        gl.enable(gl.SCISSOR_TEST);
        useGl(veil.prog);
        progNow = veil.prog;
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, bdTex);
        gl.uniform1i(veil.U.u_bd, 0);
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, veil.tex[veil.cur]);
        gl.uniform1i(veil.U.u_prev, 1);
        gl.uniform4fv(veil.U.u_map, gmap);
        gl.uniform4fv(veil.U.u_uvc, guvc);
        ran = true;
      }
      const [cx, cy, hx, hy] = bareTextBox(f32, b);
      gl.scissor(sl, 0, 1, 1);
      gl.uniform4f(veil.U.u_box, cx, cy, hx, hy);
      gl.uniform4f(veil.U.u_ink, f32[b + 8], f32[b + 9], f32[b + 10], 1);
      gl.uniform4f(veil.U.u_param, v.isNew ? 1 : 0, dt, sl, VEIL_TAU);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      if (v.isNew) v.settleLeft = 0;
      else if (backdropChanged) v.settleLeft = VEIL_SETTLE_SEC;
      else v.settleLeft = Math.max(v.settleLeft - dt, 0);
      v.isNew = false;
      v.updated = serial;
      v.cx = cx; v.cy = cy; v.hx = hx; v.hy = hy;
    }
    if (ran) veil.cur = 1 - veil.cur;
    return ran;
  }
  // (the slots of a whole frame no bare words took let go; whether any eases on)
  function veilFinalize(wholeFrame, serial) {
    let settling = false;
    for (let i = 0; i < VEIL_MAX; i++) {
      const v = veil.slots[i];
      if (v.who === 0) continue;
      if (wholeFrame && v.seen !== serial) { Object.assign(v, { who: 0, isNew: false, seen: 0, updated: 0, settleLeft: 0 }); continue; }
      if (v.settleLeft > 0) settling = true;
    }
    return settling;
  }
  // (the frame last presented: its count and ground, and whether f32 still holds it as it was drawn (lastKept), for
  // adaptive glass easing to draw it again from, scheduleAdRaf. f32 is the window's own: no other window's frame is
  // written over it, so nothing of it is copied aside)
  let lastN = 0, lastR = 0, lastG = 0, lastB = 0, lastKept = false;
  const gadBox = new Float32Array(AD_MAX * 4);
  let gadN = 0, adCurMask = 0;
  let glassIdle = 0, glassDrawn = false;
  function adForget() {
    for (let i = 0; i < AD_MAX; i++) {
      const s = adSlots[i];
      s.active = false; s.settleLeft = 0; s.updatedSerial = 0; s.seenSerial = 0; s.lastBd = null;
    }
    adLastTime = 0; adSettling = false; gadN = 0; adCurMask = 0;
  }
  function ensureAdTex() {
    if (adTex[0]) return;
    for (let i = 0; i < 2; i++) {
      const t = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, t);
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, AD_MAX, 1);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      const fb = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
      adTex[i] = t; adFb[i] = fb;
    }
    adCur = 0;
  }
  function ensureAdPeakTex() {
    if (adPeakTex) return;
    const t = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, AD_PEAK_W, AD_MAX);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    const fb = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
    adPeakTex = t; adPeakFb = fb;
  }
  function adFillUniforms() {
    if (adMode < 0) { gadN = 0; return; }
    let maxA = 0;
    for (let i = 0; i < AD_MAX; i++) {
      const s = adSlots[i];
      if (s.active) {
        gadBox[i * 4] = s.cx; gadBox[i * 4 + 1] = s.cy; gadBox[i * 4 + 2] = s.hx; gadBox[i * 4 + 3] = s.hy;
        maxA = i + 1;
      } else {
        gadBox[i * 4] = -1e9; gadBox[i * 4 + 1] = -1e9; gadBox[i * 4 + 2] = -1e9; gadBox[i * 4 + 3] = -1e9;
      }
    }
    gadN = maxA;
  }
  // (curBd: the capture the glass is seen through now; a slot last eased over another, one kept from another frame's
  // glass, eases again as if what is behind it changed)
  function adCollectAndMatch(start, count, m, backdropChanged, curBd, dt, serial, sameAgain = false, contentKey = null) {
    if (adMode <= 0 || dt < 0) return [];
    const a = start * INST;
    const kind = Math.round(f32[a + 5]);
    if (kind !== 6) return [];
    const mergedLiquid = f32[a + 23] > 0;
    const items = [];
    if (mergedLiquid) {
      const isClear = f32[a + 7] <= 0.1 && f32[a + 11] < 0.12;
      const isAdaptive = f32[a + 14] < -0.5;
      if (isAdaptive && !isClear) {
        const lum = 0.2126 * f32[a + 8] + 0.7152 * f32[a + 9] + 0.0722 * f32[a + 10];
        items.push({
          cx: (m.gb[0] + m.gb[2]) * 0.5, cy: (m.gb[1] + m.gb[3]) * 0.5,
          hx: Math.max((m.gb[2] - m.gb[0]) * 0.5, 1.0), hy: Math.max((m.gb[3] - m.gb[1]) * 0.5, 1.0),
          isDark: (f32[a + 11] >= 0.05 && lum < 0.35) ? (f32[a + 11] > 0.42 ? 2 : 1) : 0,
          isInverting: f32[a + 6] < 0 ? 1 : 0,
          tintA: Math.min(Math.max(f32[a + 11], 0), 1),
        });
      }
    } else {
      const tid = f32[a + 20];
      for (let i = start; i < count && items.length < AD_MAX; i++) {
        const b = i * INST;
        if (f32[b + 20] !== tid) continue;
        if (Math.round(f32[b + 5]) !== 6 || f32[b + 23] > 0) continue;
        const isClear = f32[b + 7] <= 0.1 && f32[b + 11] < 0.12;
        const isAdaptive = f32[b + 14] < -0.5;
        if (!isAdaptive || isClear) continue;
        const lum = 0.2126 * f32[b + 8] + 0.7152 * f32[b + 9] + 0.0722 * f32[b + 10];
        items.push({
          cx: f32[b] + f32[b + 2] * 0.5, cy: f32[b + 1] + f32[b + 3] * 0.5,
          hx: Math.max(f32[b + 2] * 0.5, 1.0), hy: Math.max(f32[b + 3] * 0.5, 1.0),
          isDark: (f32[b + 11] >= 0.05 && lum < 0.35) ? (f32[b + 11] > 0.42 ? 2 : 1) : 0,
          isInverting: f32[b + 6] < 0 ? 1 : 0,
          tintA: Math.min(Math.max(f32[b + 11], 0), 1),
        });
      }
    }
    const curThrough = m && m.through ? 1 : 0;
    const pend = [];
    for (const it of items) {
      let sid = -1, isNew = 0, modeChanged = false;
      for (let i = 0; i < AD_MAX; i++) {
        const s = adSlots[i];
        if (s.active && s.seenSerial === serial && ((s.isDark > 0) === (it.isDark > 0)) && Math.hypot(it.cx - s.cx, it.cy - s.cy) <= 2.0) {
          sid = i;
          if (s.isDark !== it.isDark || s.isInverting !== it.isInverting || Math.abs(s.tintA - it.tintA) > 0.002 || s.through !== curThrough) {
            s.isDark = it.isDark; s.isInverting = it.isInverting; s.tintA = it.tintA; s.through = curThrough; modeChanged = true;
          }
          break;
        }
      }
      if (sid < 0) {
        let bestD = AD_MATCH_DIST + 1e-3;
        for (let i = 0; i < AD_MAX; i++) {
          const s = adSlots[i];
          if (!s.active || s.seenSerial === serial || ((s.isDark > 0) !== (it.isDark > 0))) continue;
          const d = Math.hypot(it.cx - s.cx, it.cy - s.cy);
          if (d <= bestD) { bestD = d; sid = i; }
        }
        if (sid < 0) {
          for (let i = 0; i < AD_MAX; i++) if (!adSlots[i].active) { sid = i; break; }
          if (sid < 0) {
            let oldest = Infinity;
            for (let i = 0; i < AD_MAX; i++) {
              if (adSlots[i].seenSerial !== serial && adSlots[i].seenSerial < oldest) {
                oldest = adSlots[i].seenSerial; sid = i;
              }
            }
            if (sid < 0) sid = 0;
          }
          isNew = 1;
          const s = adSlots[sid];
          s.active = true; s.isDark = it.isDark; s.isInverting = it.isInverting; s.through = curThrough; s.tintA = it.tintA; s.lastBd = null; s.settleLeft = 0; s.updatedSerial = 0;
        } else if (adSlots[sid].isDark !== it.isDark || adSlots[sid].isInverting !== it.isInverting || Math.abs(adSlots[sid].tintA - it.tintA) > 0.002 || adSlots[sid].through !== curThrough) {
          adSlots[sid].isDark = it.isDark;
          adSlots[sid].isInverting = it.isInverting;
          adSlots[sid].through = curThrough;
          adSlots[sid].tintA = it.tintA;
          modeChanged = true;
        }
        const s = adSlots[sid];
        s.cx = it.cx; s.cy = it.cy; s.hx = it.hx; s.hy = it.hy; s.seenSerial = serial;
      }
      const s = adSlots[sid];
      if (!isNew && !modeChanged && s.updatedSerial === serial) continue;
      // (a capture blurred again the same, sameAgain, is in another texture of the slots': not another backdrop)
      // Only a validated capture can establish identity across frames.
      const different = contentKey && s.lastKey ? contentKey !== s.lastKey : s.lastBd !== curBd;
      const slotChanged = backdropChanged || modeChanged || (!sameAgain && different);
      s.lastKey = contentKey;
      if (isNew || slotChanged || s.settleLeft > 0) {
        if (isNew || s.tintA >= 0.88) s.settleLeft = 0;
        else if (slotChanged) s.settleLeft = AD_SETTLE_SEC;
        else s.settleLeft = Math.max(0, s.settleLeft - dt);
        s.lastBd = curBd;
        s.updatedSerial = serial;
        pend.push({ sid, isNew, isDark: s.isDark, isInverting: s.isInverting, through: s.through, tintA: s.tintA, cx: s.cx, cy: s.cy, hx: s.hx, hy: s.hy });
      }
    }
    return pend;
  }
  function adAdvanceCurMask(start, end, gb, serial, reset) {
    let mask = reset ? 0 : adCurMask;
    if (adMode >= 0 && start < end) {
      const a = start * INST;
      if (Math.round(f32[a + 5]) === 6) {
        const mergedLiquid = f32[a + 23] > 0;
        const lim = mergedLiquid ? (start + 1) : end;
        for (let i = start; i < lim; i++) {
          const b = i * INST;
          if (Math.round(f32[b + 5]) !== 6) continue;
          if (!mergedLiquid && f32[b + 23] > 0) continue;
          const isClear = (f32[b + 7] <= 0.1 && f32[b + 11] < 0.12);
          if (f32[b + 14] >= -0.5 || isClear) continue;
          const lum = 0.2126 * f32[b + 8] + 0.7152 * f32[b + 9] + 0.0722 * f32[b + 10];
          const isDark = (f32[b + 11] >= 0.05 && lum < 0.35) ? (f32[b + 11] > 0.42 ? 2 : 1) : 0;
          const cx = mergedLiquid ? (gb[0] + gb[2]) * 0.5 : (f32[b] + f32[b + 2] * 0.5);
          const cy = mergedLiquid ? (gb[1] + gb[3]) * 0.5 : (f32[b + 1] + f32[b + 3] * 0.5);
          let sid = -1;
          for (let s = 0; s < AD_MAX; s++) {
            const sl = adSlots[s];
            if (sl.active && (adMode === 0 || sl.seenSerial === serial) && ((sl.isDark > 0) === (isDark > 0)) &&
                Math.hypot(cx - sl.cx, cy - sl.cy) <= 2.0) {
              sid = s;
              break;
            }
          }
          if (sid >= 0) {
            for (let p = 0; p < AD_MAX; p++) {
              if ((mask & (1 << p)) && adSlots[p].active &&
                  Math.hypot(cx - adSlots[p].cx, cy - adSlots[p].cy) <= 2.0) {
                mask &= ~(1 << p);
              }
            }
            mask |= (1 << sid);
          }
        }
      }
    }
    if (mask !== adCurMask) {
      adCurMask = mask;
      return true;
    }
    return false;
  }
  function adRunUpdates(pend, dt) {
    if (!pend.length || !bdTex || !ensureAdProg()) return;
    ensureAdTex();
    const cur = adCur, nxt = 1 - cur;
    const hasDark = pend.some((p) => p.isDark > 0);
    gl.disable(gl.BLEND);
    gl.disable(gl.SCISSOR_TEST);
    let peakOk = false;
    if (hasDark && ensureAdPeakProg()) {
      ensureAdPeakTex();
      gl.activeTexture(gl.TEXTURE2);
      gl.bindTexture(gl.TEXTURE_2D, standTex);
      gl.bindFramebuffer(gl.FRAMEBUFFER, adPeakFb);
      gl.viewport(0, 0, AD_PEAK_W, AD_MAX);
      gl.enable(gl.SCISSOR_TEST);
      useGl(adPeakProg);
      progNow = adPeakProg;
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, bdTex);
      gl.uniform1i(ADPU.u_bd, 0);
      gl.uniform4fv(ADPU.u_map, gmap);
      gl.uniform4fv(ADPU.u_uvc, guvc);
      for (const p of pend) {
        if (p.isDark <= 0) continue;
        gl.scissor(0, p.sid, AD_PEAK_W, 1);
        gl.uniform4f(ADPU.u_box, p.cx, p.cy, p.hx, p.hy);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
      }
      gl.disable(gl.SCISSOR_TEST);
      peakOk = true;
    }
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, adFb[cur]);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, adFb[nxt]);
    gl.blitFramebuffer(0, 0, AD_MAX, 1, 0, 0, AD_MAX, 1, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    gl.bindFramebuffer(gl.FRAMEBUFFER, adFb[nxt]);
    gl.viewport(0, 0, AD_MAX, 1);
    gl.enable(gl.SCISSOR_TEST);
    useGl(adProg);
    progNow = adProg;
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, bdTex);
    gl.uniform1i(ADU.u_bd, 0);
    gl.activeTexture(gl.TEXTURE1);
    gl.bindTexture(gl.TEXTURE_2D, adTex[cur]);
    gl.uniform1i(ADU.u_prev, 1);
    gl.activeTexture(gl.TEXTURE2);
    gl.bindTexture(gl.TEXTURE_2D, (peakOk && adPeakTex) ? adPeakTex : standTex);
    gl.uniform1i(ADU.u_peak, 2);
    gl.uniform4fv(ADU.u_map, gmap);
    gl.uniform4fv(ADU.u_uvc, guvc);
    for (const p of pend) {
      gl.scissor(p.sid, 0, 1, 1);
      gl.uniform4f(ADU.u_box, p.cx, p.cy, p.hx, p.hy);
      gl.uniform4f(ADU.u_param, p.isDark > 0 ? (p.isDark + p.tintA) : -p.tintA, p.isNew + (p.through ? 2.0 : 0.0) + (p.isInverting ? 4.0 : 0.0), dt, p.sid);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
    }
    gl.activeTexture(gl.TEXTURE2);
    gl.bindTexture(gl.TEXTURE_2D, standTex);
    gl.activeTexture(gl.TEXTURE0);
    adCur = nxt;
  }
  function adNextDt() {
    if (shotAt >= 0) return 1 / 60;
    const now = performance.now() / 1000;
    const dt = adLastTime > 0 ? Math.min(Math.max(now - adLastTime, 0), 0.1) : (1 / 60);
    adLastTime = now;
    return dt;
  }
  function scheduleAdRaf(wid) {
    if (adRaf || shotAt >= 0 || rendering) return;
    // (the handle kept, a popup's too: adRaf set is what keeps a second one from being asked for)
    const raf = wid === 0 ? requestAnimationFrame : (f) => (wins[wid] && !wins[wid].closed ? wins[wid].win.requestAnimationFrame(f) : 0);
    adRaf = raf(() => {
      inWin(wid, () => {
        adRaf = 0;
        if (stopped || (!adSettling && !videoPending()) || lastN <= 0) return;
        if (shaderWaitRaf || shaderDeferred) return;
        if (wid === 0 ? pending : wins[wid]?.pending) {
          scheduleAdRaf(wid);
          return;
        }
        dirtyTold = true; dirtyWhole = false; dirty = [];
        if (isWgpuActive()) {
          wgpuState.backend.presentFromCache();
        } else {
          presentCached(true);
        }
      });
    });
  }
  function adFinalizeFrame(wholeFrame, serial) {
    let settling = false;
    for (let i = 0; i < AD_MAX; i++) {
      const s = adSlots[i];
      if (!s.active) continue;
      if (wholeFrame && s.seenSerial !== serial) {
        s.active = false; s.settleLeft = 0; s.lastBd = null; continue;
      }
      if (s.settleLeft > 0) settling = true;
    }
    if (veilFinalize(wholeFrame, serial)) settling = true;
    adSettling = settling;
    if (settling) scheduleAdRaf(winActive);
  }
  function slotsInvalidate() {
    for (const s of glassSlots) { s.valid = false; s.refs = null; }
    if (wgpuWin && wgpuWin.glassSlots) {
      for (let i = 0; i < wgpuWin.glassSlots.length; i++) {
        wgpuWin.glassSlots[i].valid = false;
        wgpuWin.glassSlots[i].refs = null;
      }
    }
  }
  function slotUsesTid(s, target) {
    if (!s || !s.valid || !s.under || !s.picked) return false;
    const u = s.under;
    for (let p = 0; p < s.picked; p++) {
      if (u[p * INST + 20] === target) return true;
    }
    return false;
  }
  function slotsInvalidateLayer(tid) {
    const target = Math.fround(tid);
    for (let i = 0; i < GLASS_SLOTS; i++) {
      if (slotUsesTid(glassSlots[i], target)) { glassSlots[i].valid = false; glassSlots[i].refs = null; }
    }
    if (wgpuWin && wgpuWin.glassSlots) {
      for (let i = 0; i < wgpuWin.glassSlots.length; i++) {
        if (slotUsesTid(wgpuWin.glassSlots[i], target)) {
          wgpuWin.glassSlots[i].valid = false;
          wgpuWin.glassSlots[i].refs = null;
        }
      }
    }
    if (!winsOpen) return;
    for (let w = 0; w < MB_WINS; w++) {
      const s = wins[w];
      if (!s || w === winActive) continue;
      if (s.glassSlots) {
        for (let i = 0; i < GLASS_SLOTS; i++) {
          if (slotUsesTid(s.glassSlots[i], target)) { s.glassSlots[i].valid = false; s.glassSlots[i].refs = null; }
        }
      }
      if (s.wgpuWin && s.wgpuWin.glassSlots) {
        for (let i = 0; i < s.wgpuWin.glassSlots.length; i++) {
          if (slotUsesTid(s.wgpuWin.glassSlots[i], target)) {
            s.wgpuWin.glassSlots[i].valid = false;
            s.wgpuWin.glassSlots[i].refs = null;
          }
        }
      }
    }
  }
  function glassLost(keepFrame = false) {
    lv = null; lvW = 0; lvH = 0; bdTex = null;
    lensLv = null; lensW = 0; lensH = 0; lensOx = 0; lensOy = 0; lensVpW = 0; lensVpH = 0; lensPh = 0;
    blTex = [null, null, null, null]; blFb = [null, null, null, null]; blW = 0; blH = 0;
    blPy = null; blPyW = 0; blPyH = 0; blPyCache = null;
    for (let i = 0; i < GLASS_SLOTS; i++) {
      const s = glassSlots[i];
      s.bt = null; s.bfb = null; s.bw = 0; s.bh = 0; s.bf = 0; s.valid = false; s.lastFrame = 0;
    }
    adTex = [null, null]; adFb = [null, null]; adPeakTex = null; adPeakFb = null; adCur = 0;
    slotsInvalidate();
    adForget();
    if (!keepFrame) {
      veil.tex = [null, null]; veil.fb = [null, null]; veil.cur = 0;
      veilForget();
      lastKept = false;
    }
  }
  function glassFree(keepFrame = false) {
    if (lv && gl) for (const l of lv) { gl.deleteTexture(l.t); gl.deleteFramebuffer(l.fb); }
    if (lensLv && gl) for (const l of lensLv) { gl.deleteTexture(l.t); gl.deleteFramebuffer(l.fb); }
    blPyCache = null;
    if (blPy && gl) for (const l of blPy) { gl.deleteTexture(l.t); gl.deleteFramebuffer(l.fb); }
    if (gl) {
      for (let j = 0; j < BLUR_LAYERS; j++) {
        if (blTex[j]) gl.deleteTexture(blTex[j]);
        if (blFb[j]) gl.deleteFramebuffer(blFb[j]);
      }
      for (let i = 0; i < GLASS_SLOTS; i++) {
        const s = glassSlots[i];
        if (s.bt) { gl.deleteFramebuffer(s.bfb); gl.deleteTexture(s.bt); }
        s.under = null; s.underN = 0; s.refs = null;
      }
      for (let i = 0; i < 2; i++) {
        if (adFb[i]) gl.deleteFramebuffer(adFb[i]);
        if (adTex[i]) gl.deleteTexture(adTex[i]);
        if (!keepFrame && veil.fb[i]) gl.deleteFramebuffer(veil.fb[i]);
        if (!keepFrame && veil.tex[i]) gl.deleteTexture(veil.tex[i]);
      }
      if (adPeakFb) gl.deleteFramebuffer(adPeakFb);
      if (adPeakTex) gl.deleteTexture(adPeakTex);
    }
    glassLost(keepFrame);
  }
  function glassIdleTick() {
    glassFrameSeq++;
    if (glassDrawn) {
      if (prewarmPlan && prewarmPlan.items !== GLASS_PREWARM_PLAN) {
        prewarmPlan.items = GLASS_PREWARM_PLAN;
        prewarmPlan.cursor = 0;
      }
      glassIdle = 0;
      // (a slot not shown for GLASS_IDLE frames let go of, though other glass is still drawn)
      if (gl) {
        for (let i = 0; i < GLASS_SLOTS; i++) {
          const s = glassSlots[i];
          if (s.bt && glassFrameSeq - s.lastFrame >= GLASS_IDLE) {
            gl.deleteFramebuffer(s.bfb); gl.deleteTexture(s.bt);
            s.bt = null; s.bfb = null; s.bw = 0; s.bh = 0; s.bf = 0;
            s.under = null; s.underN = 0; s.refs = null; s.valid = false; s.lastFrame = 0;
          }
        }
      }
    } else if (glassIdle < GLASS_IDLE && ++glassIdle === GLASS_IDLE && (lv || glassSlots.some((s) => s.bt))) {
      glassFree();
    }
    glassDrawn = false;
  }
  // every open window's glass and partial-redraw canvas given back (the page hidden), the one in place as it was after
  function trimRender() {
    for (let i = 0; i < MB_WINS; i++) {
      const s = wins[i];
      if (!s || (i !== 0 && s.closed)) continue;
      inWin(i, () => {
        // Pending f32 already refers to the bare-ink slots. Keep those two tiny
        // rows, but release the full-size surfaces even while a first draw waits.
        glassFree(i === 0 && coldDraws && shaderDeferred && lastKept);
        glassIdle = 0;
        if (cv && gl) { gl.deleteTexture(cv.t); gl.deleteFramebuffer(cv.fb); }
        if (cv2 && gl) { gl.deleteTexture(cv2.t); gl.deleteFramebuffer(cv2.fb); }
        cv = null; cv2 = null; cvOk = false; shiftHas = false;
      });
    }
    // (and the frame's buffers grown for a long list let go back to their first size)
    if (expanded.length > INST * 8192) expanded = new Float32Array(0);
    if (underIdx.length > 4096) underIdx = new Int32Array(256);
    if (fix.kind.length > 16384) frameIndexFree();
    if (f32.length > INST * 8192 && !(winActive === 0 && coldDraws && shaderDeferred)) f32 = new Float32Array(INST * 4096);
  }
  function pauseColdDraws() {
    if (!coldDraws) return;
    endColdTurn(coldDraws);
    inWin(0, () => {
      cancelShaderWait();
      shaderWaitStart = 0;
      shaderWaitHidden = false;
    });
  }
  // A main-page wait that spans a hidden, away or frozen page cannot prove a slow renderer.
  function markShaderWaitHidden() {
    inWin(0, () => {
      if (shaderWaitStart > 0) shaderWaitHidden = true;
    });
  }
  function resumeColdDraws() {
    // pageshow and visibilitychange can arrive in either order. Only queue a
    // visible frame, leaving the draw and any canvas rebuild to its callback.
    if (!coldDraws || coldPaused()) return;
    inWin(0, () => {
      if (!shaderDeferred || !lastKept || !gl || gl.isContextLost()) return;
      if (coldDraws.fence) coldDraws.started = performance.now();
      scheduleShaderWait(0, glGen);
    });
  }
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) {
      markShaderWaitHidden();
      pauseColdDraws();
      trimRender();
    } else {
      resumeColdDraws();
      for (const v of views.values()) if (isVideo(v) && v.doc === document && v.videoDirty) videoChanged(v);
    }
  });
  document.addEventListener('freeze', () => {
    pageFrozen = true;
    markShaderWaitHidden();
    pauseColdDraws();
  });
  document.addEventListener('resume', () => {
    pageFrozen = false;
    resumeColdDraws();
  });
  window.addEventListener('pagehide', (e) => {
    pageAway = true;
    markShaderWaitHidden();
    pauseColdDraws();
    if (coldDraws && !e.persisted) inWin(0, () => dropPendingFences(pendingFences));
  });
  window.addEventListener('pageshow', () => {
    pageAway = false;
    resumeColdDraws();
  });
  function ensureLevels(w, h) {
    if (lv && lvW >= w && lvH >= h) return;
    if (lv) for (const l of lv) { gl.deleteTexture(l.t); gl.deleteFramebuffer(l.fb); }
    lvW = Math.min(Math.max(rtW(), w), Math.max(512, Math.ceil(Math.max(w, lvW) / 256) * 256));
    lvH = Math.min(Math.max(rtH(), h), Math.max(512, Math.ceil(Math.max(h, lvH) / 256) * 256));
    lv = [];
    for (let j = 0; j < 4; j++) lv.push(levelTex(j === 0 ? gl.RGBA8 : gl.RGB10_A2, (lvW + (1 << j) - 1) >> j, (lvH + (1 << j) - 1) >> j));
    lv.push(levelTex(gl.RGB10_A2, lvW, lvH));
    for (let j = 1; j < 4; j++) lv.push(levelTex(gl.RGB10_A2, lv[j].w, lv[j].h));
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
  }
  function lvScratch(j) {
    return j > 0 ? lv[4 + j] : lv[4];
  }
  function canInvalidatePostTarget(dst, clear) {
    if (!dst || dst.fb == null || !gl || typeof gl.invalidateFramebuffer !== 'function' || isWebKitBrowser()) {
      return false;
    }
    if (clear) return !!(blPy && blPy.includes(dst));
    return !!(lv && dst !== lv[0] && lv.includes(dst));
  }
  function ensureLensLevels(w, h) {
    if (lensLv && lensW >= w && lensH >= h) return;
    if (lensLv) for (const l of lensLv) { gl.deleteTexture(l.t); gl.deleteFramebuffer(l.fb); }
    const maxW = Math.max(rtW(), 2048);
    const maxH = Math.max(rtH(), 2048);
    const nw = Math.max(w, Math.min(maxW, (w + 255) & ~255));
    const nh = Math.max(h, Math.min(maxH, (h + 255) & ~255));
    lensW = Math.max(nw, lensW); lensH = Math.max(nh, lensH);
    lensLv = [
      levelTex(gl.RGBA8, lensW, lensH),
      levelTex(gl.RGBA8, (lensW + 1) >> 1, (lensH + 1) >> 1),
      levelTex(gl.RGBA8, (lensW + 3) >> 2, (lensH + 3) >> 2),
      levelTex(gl.RGBA8, lensW, lensH),
    ];
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
  }
  function postPass(src, sw, sh, dst, w, h, mode, sg, dx, dy, clear = false, cArr = null, srcOx = 0, srcOy = 0) {
    const pm = getPostMode(mode);
    if (!pm) return false;
    if (progNow !== pm.p) {
      progNow = pm.p;
      useGl(pm.p);
    }
    const u = pm.u;
    gl.bindFramebuffer(gl.FRAMEBUFFER, dst.fb);
    // Discard stale tile memory on non-WebKit TBDR GPUs before writing pooled blur levels/scratches.
    // Safari/WebKit stalls ~1 ms per invalidateFramebuffer call, so skip it there; downstream samplers
    // clamp strictly inside the written (0,0,w,h) / scissor sub-rect (and blPy passes clear whole).
    if (canInvalidatePostTarget(dst, clear)) {
      gl.invalidateFramebuffer(gl.FRAMEBUFFER, [gl.COLOR_ATTACHMENT0]);
    }
    if (clear) {
      gl.clearColor(0, 0, 0, 0);
      gl.clear(gl.COLOR_BUFFER_BIT);
    }
    gl.viewport(0, 0, w, h);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, src.t);
    if (u.u_a) gl.uniform4f(u.u_a, 1 / src.w, 1 / src.h, mode, sg);
    if (u.u_b) {
      if (mode === 1 || mode === 8) {
        gl.uniform4f(u.u_b, (srcOx + sw - 0.5) / src.w, (srcOy + sh - 0.5) / src.h, srcOx / src.w, srcOy / src.h);
      } else {
        gl.uniform4f(u.u_b, (sw - 0.5) / src.w, (sh - 0.5) / src.h, dx, dy);
      }
    }
    if (cArr && u.u_c) gl.uniform4fv(u.u_c, cArr);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    return true;
  }
  // The post program's other units (u_lv1..3) let go of the levels: a level still bound to an active sampler while a
  // later pass draws into it is a feedback loop (INVALID_OPERATION on WebGL2, the draw dropped).
  function unbindPostExtra() {
    gl.activeTexture(gl.TEXTURE1); gl.bindTexture(gl.TEXTURE_2D, null);
    gl.activeTexture(gl.TEXTURE2); gl.bindTexture(gl.TEXTURE_2D, null);
    gl.activeTexture(gl.TEXTURE3); gl.bindTexture(gl.TEXTURE_2D, null);
    gl.activeTexture(gl.TEXTURE0);
  }
  // ---- partial redraw ----
  // Whole frames draw straight to the window until partial redraws or scroll-shifts allocate cv; once cv exists at
  // the canvas size, whole frames draw into cv so cvOk stays valid across occasional dirtyWhole frames without forcing
  // a second full-screen redraw on the next partial frame.
  let cv = null, cv2 = null, cvOk = false, target = null;
  let ufVpW = -1, ufVpH = -1;
  // (an offscreen render: each frame read back as it is drawn, H.renderPixels)
  let rendering = false;
  let dirty = [], dirtyWhole = false, dirtyTold = false, missing = false, drewMissing = false, cutOn = false;
  let shiftHas = false, shiftCx = 0, shiftCy = 0, shiftCw = 0, shiftCh = 0, shiftDxPx = 0, shiftDyPx = 0;
  const cut = [0, 0, 0, 0];
  let glassLightAngle = 0;
  function invalidateWgpuSurfaces(allWins = false) {
    if (wgpuWin) { wgpuWin.cvOk = false; wgpuWin.swapOk = false; }
    if (allWins) {
      for (const s of Object.values(wins)) {
        if (s && s.wgpuWin) { s.wgpuWin.cvOk = false; s.wgpuWin.swapOk = false; }
      }
    }
  }
  function webglGlassLightAngle(rad) {
    const next = (Number.isFinite(rad) && rad !== 0) ? rad : 0;
    if (next === glassLightAngle) return;
    glassLightAngle = next;
    progGen++;
    cvOk = false;
    invalidateWgpuSurfaces(false);
  }
  function webglRenderDirty(x, y, w, h) {
    dirtyTold = true;
    if (w < 0 || h < 0) dirtyWhole = true;
    else if (w > 0 && h > 0) dirty.push([x, y, w, h]);
  }
  function webglRenderScrollShift(cx, cy, cw, ch, dxPx, dyPx) {
    const dx = dxPx | 0, dy = dyPx | 0;
    if (dx === 0 && dy === 0) return;
    dirtyTold = true;
    if (shiftHas) {
      dirtyWhole = true;
      shiftHas = false;
      return;
    }
    shiftHas = true;
    shiftCx = cx; shiftCy = cy; shiftCw = cw; shiftCh = ch;
    shiftDxPx = dx; shiftDyPx = dy;
  }
  function webglReadCanvasRgba() {
    const w = canvas.width, h = canvas.height, row = w * 4;
    const px = new Uint8Array(row * h), out = new Uint8Array(row * h);
    gl.readPixels(0, 0, w, h, gl.RGBA, gl.UNSIGNED_BYTE, px);
    for (let y = 0; y < h; y++) out.set(px.subarray((h - 1 - y) * row, (h - y) * row), y * row);
    return { w, h, px: out };
  }
  function webglRenderInfo() {
    const x = gl.getExtension('WEBGL_debug_renderer_info');
    return x ? gl.getParameter(x.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER);
  }
  function webglDrive(kind) {
    if (kind === 11) return contextAnew;
    if (kind !== 10) return false;
    contextLoser = gl.getExtension('WEBGL_lose_context');
    if (!contextLoser) return false;
    contextAnew = false;
    contextLoser.loseContext();
    return true;
  }
  function webglIsLost() {
    return !gl || (typeof gl.isContextLost === 'function' && gl.isContextLost());
  }
  const webglBackend = {
    kind: 'webgl2',
    info: webglRenderInfo,
    readCanvasRgba: webglReadCanvasRgba,
    drive: webglDrive,
    present: webglPresent,
    canPresentQuiet,
    renderDirty: webglRenderDirty,
    renderScrollShift: webglRenderScrollShift,
    glassLightAngle: webglGlassLightAngle,
    isLost: webglIsLost,
  };
  let renderBackend = webglBackend;
  H.backendKind = () => activeBackendKind;
  H.backendInfo = () => {
    let renderer = '';
    if (activeBackendKind === 'webgpu' || (activeBackendKind === 'webgl2' && gl)) {
      try { renderer = String(renderBackend.info() ?? ''); } catch { renderer = ''; }
    }
    return {
      backend: activeBackendKind,
      requested: requestedBackend(),
      fallbackReason: backendFallbackReason,
      renderer,
    };
  };
  H.glassLightAngle = (rad) => renderBackend.glassLightAngle(rad);
  H.renderDirty = (x, y, w, h) => renderBackend.renderDirty(x, y, w, h);
  H.renderScrollShift = (cx, cy, cw, ch, dxPx, dyPx) => renderBackend.renderScrollShift(cx, cy, cw, ch, dxPx, dyPx);
  // the parts of the frame the next one draws, from what was said of them (taken: a frame nothing was said for is
  // drawn whole), each as `cut` is; null: all of it. `kept`: cv holds the frame before
  function takeParts(kept, settleBoxes, settleStart) {
    const told = dirtyTold, whole = dirtyWhole, said = dirty;
    dirtyTold = false;
    dirtyWhole = false;
    dirty = [];
    if (!told || whole || !kept || missing) return null;
    const W = canvas.width, Hh = canvas.height, out = [];
    for (let index = 0; index < said.length; index++) {
      const [x, y, w, h] = said[index];
      if (x * dpr >= W || y * dpr >= Hh || (x + w) * dpr <= 0 || (y + h) * dpr <= 0) continue;
      // (whole pixels round it, and one more)
      const x0 = Math.max(0, Math.floor(x * dpr) - 1), y0 = Math.max(0, Math.floor(y * dpr) - 1);
      const x1 = Math.min(W, Math.ceil((x + w) * dpr) + 1), y1 = Math.min(Hh, Math.ceil((y + h) * dpr) + 1);
      if (x1 > x0 && y1 > y0) {
        out.push([x0, Hh - y1, x1 - x0, y1 - y0]);
        // Keep immutable endpoints: closure grows the scissor rectangles in place.
        if (settleBoxes && index >= settleStart) settleBoxes.push([x0, Hh - y1, x1, Hh - y0]);
      }
    }
    return out;
  }
  // A private first draw and the canvas baseline it prepares must never fall through
  // to drawing into the default framebuffer on an incomplete allocation.
  function colorTarget(format, w, h, check) {
    let t, fb;
    try {
      t = gl.createTexture();
      if (!t) return null;
      gl.bindTexture(gl.TEXTURE_2D, t);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.texStorage2D(gl.TEXTURE_2D, 1, format, w, h);
      fb = gl.createFramebuffer();
      if (fb) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
        if (!check || gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE) return { t, fb, w, h };
      }
    } catch (e) {
      if (!check) throw e;
    }
    if (fb) gl.deleteFramebuffer(fb);
    if (t) gl.deleteTexture(t);
    return null;
  }
  // cv the canvas's size: made again at another, what it held lost
  function ensureCanvas(check = false) {
    const W = canvas.width, Hh = canvas.height;
    if (cv && cv.w === W && cv.h === Hh) return;
    if (cv) { gl.deleteTexture(cv.t); gl.deleteFramebuffer(cv.fb); }
    if (cv2) { gl.deleteTexture(cv2.t); gl.deleteFramebuffer(cv2.fb); cv2 = null; }
    cv = null;
    cvOk = false;
    if (!(W > 0 && Hh > 0)) return;
    // After a failed full-size allocation, don't retry it on every frame.
    // A new size or a new context gets a fresh attempt.
    const cold = winActive === 0 && coldDraws;
    if (cold && cold.failedCanvas) {
      if (cold.failedCanvas.w === W && cold.failedCanvas.h === Hh) return;
      cold.failedCanvas = null;
    }
    cv = colorTarget(gl.RGBA8, W, Hh, check);
    if (check && !cv) cold.failedCanvas = { w: W, h: Hh };
  }
  function ensureCanvas2() {
    const W = canvas.width, Hh = canvas.height;
    if (cv2 && cv2.w === W && cv2.h === Hh) return;
    if (cv2) { gl.deleteTexture(cv2.t); gl.deleteFramebuffer(cv2.fb); }
    cv2 = null;
    if (!(W > 0 && Hh > 0)) return;
    cv2 = colorTarget(gl.RGBA8, W, Hh, true);
  }
  function shiftStretched() {
    return !(cssW > 0) || !(cssH > 0) || !(dpr > 0) ||
      Math.abs(cssW * dpr - canvas.width) >= 0.5 || Math.abs(cssH * dpr - canvas.height) >= 0.5;
  }
  function shiftBlitTrimmed(dx0, dy0, dx1, dy1, ox, oy, cov) {
    let changed = true;
    while (changed && dx1 > dx0 && dy1 > dy0) {
      changed = false;
      for (let j = 0; j < cov.length && dx1 > dx0 && dy1 > dy0; j++) {
        const c = cov[j];
        if (c[0] <= dx0 && c[2] >= dx1) {
          if (c[1] <= dy0 && c[3] > dy0) { dy0 = c[3]; changed = true; }
          if (c[3] >= dy1 && c[1] < dy1) { dy1 = c[1]; changed = true; }
        }
        if (dy1 > dy0 && c[1] <= dy0 && c[3] >= dy1) {
          if (c[0] <= dx0 && c[2] > dx0) { dx0 = c[2]; changed = true; }
          if (c[2] >= dx1 && c[0] < dx1) { dx1 = c[0]; changed = true; }
        }
      }
    }
    if (dx1 > dx0 && dy1 > dy0) {
      gl.blitFramebuffer(dx0 + ox, dy0 + oy, dx1 + ox, dy1 + oy, dx0, dy0, dx1, dy1, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    }
  }
  // Frames scrolled are shown straight from cv, moved by how far they have gone since it was drawn, with what that does
  // not hold drawn on the window itself: one pass over the window a frame, not one to move cv and another to show it.
  // cv.ride: the box scrolled, how far (canvas pixels, y up), and the parts of the window cv does not hold. Those are
  // drawn again each frame till cv is brought level, a pass over the window: once drawing them has cost as much (a pixel
  // drawn RIDE_DRAWN times one moved; `spent`, in pixels moved), or a frame scrolls nothing.
  const RIDE_DRAWN = 3, RIDE_PARTS = 8, RIDE_JOIN = 32;
  function rideNext(was, doShift, parts) {
    if (!doShift) return was && { ...was, parts: rideJoin(was.parts.concat(parts)) };
    const W = canvas.width, Hh = canvas.height;
    const bx0 = Math.max(0, Math.ceil(shiftCx * dpr - 1e-6)), bx1 = Math.min(W, Math.floor((shiftCx + shiftCw) * dpr + 1e-6));
    const by1Gl = Hh - Math.max(0, Math.ceil(shiftCy * dpr - 1e-6));
    const by0Gl = Hh - Math.min(Hh, Math.floor((shiftCy + shiftCh) * dpr + 1e-6));
    const dx = shiftDxPx, dy = -shiftDyPx;
    if (!was) return { bx0, by0Gl, bx1, by1Gl, dx, dy, parts, spent: 0 };
    const own = partsArea(parts);
    // (another box scrolled: what cv lacks cannot be told any more)
    if (was.bx0 !== bx0 || was.bx1 !== bx1 || was.by0Gl !== by0Gl || was.by1Gl !== by1Gl) return null;
    const out = [];
    const put = (x0, y0, x1, y1) => { if (x1 > x0 && y1 > y0) out.push([x0, y0, x1 - x0, y1 - y0]); };
    for (const [x, y, w, h] of was.parts) {
      const x1 = x + w, y1 = y + h, ix0 = Math.max(x, bx0), iy0 = Math.max(y, by0Gl), ix1 = Math.min(x1, bx1), iy1 = Math.min(y1, by1Gl);
      if (ix1 <= ix0 || iy1 <= iy0) { put(x, y, x1, y1); continue; }
      put(Math.max(bx0, ix0 + dx), Math.max(by0Gl, iy0 + dy), Math.min(bx1, ix1 + dx), Math.min(by1Gl, iy1 + dy));
      put(x, y, x1, iy0); put(x, iy1, x1, y1); put(x, iy0, ix0, iy1); put(ix1, iy0, x1, iy1);
    }
    const all = rideJoin(out.concat(parts));
    return {
      bx0, by0Gl, bx1, by1Gl, dx: was.dx + dx, dy: was.dy + dy, parts: all,
      spent: was.spent + RIDE_DRAWN * Math.max(0, partsArea(all) - own),
    };
  }
  // Parts whose joint box is no larger than they are apart (some pixels aside) made one. More than RIDE_JOIN are left
  // as they are, not held against each other: too many to be shown from cv, which this frame brings level.
  function rideJoin(parts) {
    if (parts.length > RIDE_JOIN) return parts;
    for (let i = 0; i < parts.length; i++) {
      for (let j = i + 1; j < parts.length; j++) {
        const a = parts[i], b = parts[j];
        const x = Math.min(a[0], b[0]), y = Math.min(a[1], b[1]);
        const w = Math.max(a[0] + a[2], b[0] + b[2]) - x, h = Math.max(a[1] + a[3], b[1] + b[3]) - y;
        if (w * h > a[2] * a[3] + b[2] * b[3] + 4096) continue;
        parts[i] = [x, y, w, h];
        parts.splice(j, 1);
        i = -1;
        break;
      }
    }
    return parts;
  }
  const partsArea = (parts) => parts.reduce((sum, p) => sum + p[2] * p[3], 0);
  // Whether a frame scrolled is shown straight from cv: cv is not yet worth bringing level, and nothing reads it back.
  function rideShown(ride, parts) {
    return parts.length <= RIDE_PARTS && ride.spent <= canvas.width * canvas.height &&
      refFrameName === null && !rendering && shotAt < 0;
  }

  // Ping-pong scroll-blit matching gles_render.h canvas_shift_blit: copy unchanged outer margins plus shifted interior
  // from srcFb to dstFb, trimmed against parts that drawFrame redraws immediately after.
  function canvasShiftBlit(srcFb, dstFb, parts, ride) {
    const W = canvas.width, Hh = canvas.height;
    if (!(W > 0 && Hh > 0) || shiftStretched()) return false;
    const { bx0, by0Gl, bx1, by1Gl, dx: dxGl, dy: dyGl } = ride;
    const bw = bx1 - bx0, bh = by1Gl - by0Gl;
    if (bw <= 0 || bh <= 0 || Math.abs(dxGl) >= bw || Math.abs(dyGl) >= bh) return false;
    const cov = [];
    for (let j = 0; j < parts.length; j++) {
      const p = parts[j];
      const rx0 = Math.max(0, p[0]), ry0 = Math.max(0, p[1]);
      const rx1 = Math.min(W, p[0] + p[2]), ry1 = Math.min(Hh, p[1] + p[3]);
      if (rx1 > rx0 && ry1 > ry0) cov.push([rx0, ry0, rx1, ry1]);
    }
    gl.disable(gl.SCISSOR_TEST);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, srcFb);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, dstFb);
    if (by0Gl > 0) shiftBlitTrimmed(0, 0, W, by0Gl, 0, 0, cov);
    if (by1Gl < Hh) shiftBlitTrimmed(0, by1Gl, W, Hh, 0, 0, cov);
    if (bx0 > 0) shiftBlitTrimmed(0, by0Gl, bx0, by1Gl, 0, 0, cov);
    if (bx1 < W) shiftBlitTrimmed(bx1, by0Gl, W, by1Gl, 0, 0, cov);
    const dx0 = Math.max(bx0, bx0 + dxGl), dx1 = Math.min(bx1, bx1 + dxGl);
    const dy0 = Math.max(by0Gl, by0Gl + dyGl), dy1 = Math.min(by1Gl, by1Gl + dyGl);
    if (dx1 > dx0 && dy1 > dy0) shiftBlitTrimmed(dx0, dy0, dx1, dy1, -dxGl, -dyGl, cov);
    gl.bindFramebuffer(gl.FRAMEBUFFER, dstFb);
    return true;
  }

  function grabOf(start, end, count, donorOf = null, boundsOnly = false, clearBg = curClearBg) {
    const a = start * INST;
    // For frosted glass (kind 5), negative slot 7 is contained; for liquid glass (kind 6), negative slot 7 encodes clear-lens zoom.
    const kind = Math.round(f32[a + 5]);
    const sc = rtScale();
    const bp = glassBlurPlan(a, kind, sc);
    const { isContained, isProgressive, blur, dualW, isDual, dualWsp, sp, k, sg } = bp;
    const mergedLiquid = kind === 6 && f32[a + 23] > 0;
    const unmergedLiquid = kind === 6 && !mergedLiquid;
    const clearRefractScale = (kind === 6 && Math.abs(f32[a + 7]) < 0.01 && f32[a + 11] > 0.005 && f32[a + 11] < 0.31) ? 2.20 : 1.0;
    let margin = (isContained || isProgressive) ? 0 : 3 * blur + (kind === 6 ? f32[a + 21] * clearRefractScale * (1 + Math.abs(f32[a + 22])) + Math.max(f32[a + 23], 0) : 0) + 2;
    let x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    let mN = 0;
    if (!boundsOnly) { grabShape.fill(0); grabRad.fill(0); }
    const mShape = grabShape, mRad = grabRad;
    for (let i = start; i < end; i++) {
      const b = i * INST;
      let bx0 = Math.max(f32[b], f32[b + 16]), by0 = Math.max(f32[b + 1], f32[b + 17]);
      let bx1 = Math.min(f32[b] + f32[b + 2], f32[b + 18]), by1 = Math.min(f32[b + 1] + f32[b + 3], f32[b + 19]);
      if (kind === 6) {
        const m = Math.max(unmergedLiquid ? f32[b + 23] : f32[a + 23], 0) + ((unmergedLiquid && f32[b + 23] <= -2.5) ? 13 : ((unmergedLiquid && f32[b + 23] < -0.5) ? 8 : 0));
        bx0 = f32[b] - m; by0 = f32[b + 1] - m; bx1 = f32[b] + f32[b + 2] + m; by1 = f32[b + 1] + f32[b + 3] + m;
        if (!boundsOnly && mergedLiquid && mN < 8) {
          for (let k = 0; k < 4; k++) mShape[mN * 4 + k] = f32[b + k];
          if (Math.max(Math.abs(f32[b + 36]), Math.abs(f32[b + 37]), Math.abs(f32[b + 38]), Math.abs(f32[b + 39])) > 0) {
            for (let k = 0; k < 4; k++) mRad[mN * 4 + k] = f32[b + 36 + k];
          } else {
            for (let k = 0; k < 4; k++) mRad[mN * 4 + k] = f32[b + 4];
          }
          mN++;
        }
        if (unmergedLiquid) {
          const bm = 3 * blur + f32[b + 21] * clearRefractScale * (1 + Math.abs(f32[b + 22])) + Math.max(f32[b + 23], 0) + 2;
          if (bm > margin) margin = bm;
        }
      } else if (kind === 5 && f32[b + 21] === 0 && f32[b + 22] === 0 && f32[b + 23] < -0.5) {
        const tp = f32[b + 23] <= -2.5 ? 13 : 8;
        bx0 = Math.max(f32[b] - tp, f32[b + 16]); by0 = Math.max(f32[b + 1] - tp, f32[b + 17]);
        bx1 = Math.min(f32[b] + f32[b + 2] + tp, f32[b + 18]); by1 = Math.min(f32[b + 1] + f32[b + 3] + tp, f32[b + 19]);
      }
      x0 = Math.min(x0, bx0); y0 = Math.min(y0, by0); x1 = Math.max(x1, bx1); y1 = Math.max(y1, by1);
    }
    // (its capture's instances further on: frameIndex's, in order)
    const ix = frameIndex(count);
    const sameTid = (kind === 5 || unmergedLiquid) && f32[a + 20] < 0 ? ix.tidAt.get(f32[a + 20]) : null;
    for (let q = 0; sameTid && q < sameTid.length; q++) {
      const i = sameTid[q];
      if (i < end) continue;
      const b = i * INST;
      if (unmergedLiquid) {
        const m = Math.max(f32[b + 23], 0) + (f32[b + 23] <= -2.5 ? 13 : (f32[b + 23] < -0.5 ? 8 : 0));
        x0 = Math.min(x0, f32[b] - m); y0 = Math.min(y0, f32[b + 1] - m);
        x1 = Math.max(x1, f32[b] + f32[b + 2] + m); y1 = Math.max(y1, f32[b + 1] + f32[b + 3] + m);
        {
          const bm = 3 * blur + f32[b + 21] * clearRefractScale * (1 + Math.abs(f32[b + 22])) + Math.max(f32[b + 23], 0) + 2;
          if (bm > margin) margin = bm;
        }
      } else {
        const t5 = f32[b + 21] === 0 && f32[b + 22] === 0 && f32[b + 23] < -0.5 ? (f32[b + 23] <= -2.5 ? 13 : 8) : 0;
        x0 = Math.min(x0, Math.max(f32[b] - t5, f32[b + 16])); y0 = Math.min(y0, Math.max(f32[b + 1] - t5, f32[b + 17]));
        x1 = Math.max(x1, Math.min(f32[b] + f32[b + 2] + t5, f32[b + 18])); y1 = Math.max(y1, Math.min(f32[b + 1] + f32[b + 3] + t5, f32[b + 19]));
      }
    }
    // (what bare adaptive words after it sample, behind their whole box (bareTextBox): in the capture too, not clamped to
    // its edge; but those a donor's capture serves, computeDonorPlan)
    let capX0 = x0, capY0 = y0, capX1 = x1, capY1 = y1;
    // (a progressive blur's capture past the edges it fades at, its halo's, from its own box before the bare words below
    // widen it, as glass_damage.h does: progCaptureReach)
    if (isProgressive) [capX0, capY0, capX1, capY1] = progCaptureReach(a, blur, [capX0, capY0, capX1, capY1]);
    for (let i = end; i < count; ) {
      const b = i * INST;
      const bk = Math.round(f32[b + 5]);
      if (bk === 8) {
        let childN = Math.round(f32[b + 12]);
        if (childN < 0) childN = 0;
        if (i + 1 + childN > count) childN = count - i - 1;
        i += 1 + childN;
        continue;
      }
      if ((bk === 5 || bk === 6) && f32[b + 20] < 0 && f32[b + 20] !== f32[a + 20]) break;
      if ((bk === 2 || bk === 7 || bk === 10 || bk === 11 || bk === 18) && f32[b + 23] < 0 && (!donorOf || donorOf[i] >= 0)) {
        let cx, cy, hx, hy;
        if (bk === 2 || bk === 7) {
          [cx, cy, hx, hy] = bareTextBox(f32, b);
        } else if (bk === 10) {
          cx = f32[b] + f32[b + 2] * 0.5; cy = f32[b + 1] + f32[b + 3] * 0.5;
          hx = hy = Math.max(-f32[b + 23] * 0.5, 1.0);
        } else {
          cx = f32[b] + f32[b + 2] * 0.5 + f32[b + 6]; cy = f32[b + 1] + f32[b + 3] * 0.5 + f32[b + 7];
          hx = hy = Math.max(-f32[b + 23] * 0.5, 1.0);
        }
        capX0 = Math.min(capX0, cx - hx); capY0 = Math.min(capY0, cy - hy);
        capX1 = Math.max(capX1, cx + hx); capY1 = Math.max(capY1, cy + hy);
      }
      i++;
    }
    const W = rtW(), Hh = rtH();
    // in the canvas's pixels, from its foot (GL's way up)
    const px0 = Math.max(0, Math.floor((capX0 - margin) * sc)), px1 = Math.min(W, Math.ceil((capX1 + margin) * sc));
    const pb0 = Math.max(0, Hh - Math.ceil((capY1 + margin) * sc)), pb1 = Math.min(Hh, Hh - Math.floor((capY0 - margin) * sc));
    if (px1 <= px0 || pb1 <= pb0 || x1 <= x0 || y1 <= y0) return null;
    if (boundsOnly) return { px0, pb0, w: px1 - px0, h: pb1 - pb0, top: Hh };
    // (a capture outside the part drawn: neither copied nor drawn. One that meets it is in it whole: @damage)
    if (cutOn && (px1 <= cut[0] || cut[0] + cut[2] <= px0 || pb1 <= cut[1] || cut[1] + cut[3] <= pb0)) return null;
    const w = px1 - px0, h = pb1 - pb0;
    // (a progressive blur cut round contained too, its box its capture's: contained.h)
    const contained = (isContained || isProgressive) && (f32[a + 4] !== 0 ||
      [24, 25, 26, 27, 44, 45, 46, 47].some((i) => f32[a + i] > 0));
    let edge = null;
    if (contained) {
      edge = grabEdge;
      edge.set([px0 / sc, (Hh - pb0) / sc, 1 / sc, -1 / sc], 0);
      edge.set([f32[a], f32[a + 1], f32[a] + f32[a + 2], f32[a + 1] + f32[a + 3]], 4);
      if (isProgressive) {
        edge[4] = Math.min(edge[4], capX0); edge[5] = Math.min(edge[5], capY0);
        edge[6] = Math.max(edge[6], capX1); edge[7] = Math.max(edge[7], capY1);
      }
      for (let i = 0; i < 4; i++) {
        // (the rounded rect it is cut to whole, 60-63; with none, its square cut, 16-19: contained.h)
        edge[8 + i] = f32[a + 36 + i]; edge[12 + i] = f32[a + (f32[a + 24] > 0 || f32[a + 25] > 0 || f32[a + 26] > 0 || f32[a + 27] > 0 ? 60 : 16) + i];
        edge[16 + i] = f32[a + 24 + i]; edge[20 + i] = f32[a + 28 + i];
        edge[24 + i] = f32[a + 40 + i]; edge[28 + i] = f32[a + 44 + i]; edge[32 + i] = f32[a + 48 + i];
      }
    }
    const fade = isProgressive ? [f32[a + 52], f32[a + 53], f32[a + 54], f32[a + 55]] : null;
    const fadex = isProgressive ? [f32[a + 56], f32[a + 57], f32[a + 58], f32[a + 59]] : null;
    let visX = 0, visY = 0, visW = w, visH = h;
    if (isProgressive) {
      let vx0 = Math.floor(x0 * sc) - px0 - 2;
      let vy0 = (Hh - Math.ceil(y1 * sc)) - pb0 - 2;
      let vx1 = Math.ceil(x1 * sc) - px0 + 2;
      let vy1 = (Hh - Math.floor(y0 * sc)) - pb0 + 2;
      if (vx0 < 0) vx0 = 0;
      if (vy0 < 0) vy0 = 0;
      if (vx1 > w) vx1 = w;
      if (vy1 > h) vy1 = h;
      if (vx1 <= vx0) { vx0 = 0; vx1 = w; }
      if (vy1 <= vy0) { vy0 = 0; vy1 = h; }
      visX = vx0; visY = vy0; visW = vx1 - vx0; visH = vy1 - vy0;
    }
    let through = kind === 6 && clearBg;
    if (kind === 6) {
      const gx0 = capX0 - margin, gy0 = capY0 - margin, gx1 = capX1 + margin, gy1 = capY1 + margin;
      // (the holes before it: frameIndex's)
      for (let q = 0; q < ix.holesN; q++) {
        const i = ix.holes[q];
        if (i >= start) break;
        if (ix.kind[i] !== 9) continue; // This video is a picture during the draw.
        const b = i * INST;
        const hx0 = Math.max(f32[b], f32[b + 16]), hy0 = Math.max(f32[b + 1], f32[b + 17]);
        const hx1 = Math.min(f32[b] + f32[b + 2], f32[b + 18]), hy1 = Math.min(f32[b + 1] + f32[b + 3], f32[b + 19]);
        if (hx0 < hx1 && hy0 < hy1 && hx0 < gx1 && gx0 < hx1 && hy0 < gy1 && gy0 < hy1) {
          through = true;
          break;
        }
      }
    }
    return {
      px0, pb0, w, h, top: Hh, k, contained, progressive: isProgressive, dualScale: isDual, dualW, dualWsp, n: mN, through, sg, sp, fade, fadex,
      visX, visY, visW, visH,
      gb: [x0 - 2, y0 - 2, x1 + 2, y1 + 2],
      shape: mShape, rad: mRad, edge,
    };
  }

  // (how many instances after the lens at `i` are its children, of the `n`)
  function lensChildren(i, n) {
    let c = Math.round(f32[i * INST + 12]);
    if (c < 0) c = 0;
    if (i + 1 + c > n) c = n - i - 1;
    return c;
  }

  // A lens or layer starts a new capture scope. Images (including streams and
  // layer textures) use texture unit 1 and leave the glass on unit 2.
  function resetsGlassBinding(kind) {
    return kind === 8 || kind === 14 || kind === 15;
  }

  // Parts as edges (x0, y0, x1, y1). Crossing strips are kept apart where the box around both would draw more than half
  // as much again (glass_damage.h mb_damage_mergeable): a scrolled list's two bars and the column of pixels beside it
  // made one part of the whole canvas.
  function partsMergeable(a, b) {
    if (a[0] >= b[2] || b[0] >= a[2] || a[1] >= b[3] || b[1] >= a[3]) return false;
    const w = Math.max(a[2], b[2]) - Math.min(a[0], b[0]), h = Math.max(a[3], b[3]) - Math.min(a[1], b[1]);
    return w * h <= 1.5 * ((a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]));
  }

  // The ends of a part a larger one draws already, cut off it (glass_damage.h mb_damage_trim_strips).
  function trimStripParts(parts) {
    for (const a of parts) {
      for (const b of parts) {
        if ((a[2] - a[0]) * (a[3] - a[1]) >= (b[2] - b[0]) * (b[3] - b[1]) || partsMergeable(a, b)) continue;
        for (let axis = 0; axis < 2; axis++) {
          const cross = 1 - axis;
          if (b[cross] > a[cross] || b[cross + 2] < a[cross + 2]) continue;
          if (b[axis] <= a[axis] && a[axis] < b[axis + 2] && b[axis + 2] < a[axis + 2]) a[axis] = b[axis + 2];
          if (a[axis] < b[axis] && b[axis] < a[axis + 2] && a[axis + 2] <= b[axis + 2]) a[axis + 2] = b[axis];
        }
      }
    }
  }

  function closeGlassParts(parts, count, donorOf, key, bounds = null, settleBoxes = null, matchSlot = null) {
    if (!parts || !parts.length || count <= 0) return;
    const W = rtW(), Hh = rtH();
    const grabs = [], wasCut = cutOn;
    cutOn = false;
    captureKeys.clear();
    const seenTids = new Set();
    let pieces = count, depth = 0, bound = 0;
    while (pieces > 0 && Math.round(f32[(pieces - 1) * INST + 5]) === 12) pieces--;
    for (let start = 0; start < pieces;) {
      const kind = Math.round(f32[start * INST + 5]);
      const tid = f32[start * INST + 20] | 0;
      if (kind === 12) { start++; continue; }
      if (resetsGlassBinding(kind)) bound = 0;
      if (kind === 8) {
        start += 1 + lensChildren(start, pieces);
        continue;
      }
      if (kind === 14 || kind === 15) {
        if (kind === 14) depth++;
        else if (depth) depth--;
        start++;
        continue;
      }
      if (tid >= 0 || tid === bound) { start++; continue; }
      // Damage probes can visit captures out of order. Reject ambiguous
      // child IDs before any parent can pin a stale hit.
      const keyId = f32[start * INST + 20];
      if (seenTids.has(keyId)) captureKeys.set(keyId, null);
      else seenTids.add(keyId);
      let end = start + 1;
      while (end < pieces && (f32[end * INST + 20] | 0) === tid && Math.round(f32[end * INST + 5]) === kind) end++;
      bound = tid;
      const m = grabOf(start, end, count, donorOf, true);
      if (m) {
        if (bounds && !depth && (kind === 5 || kind === 6)) bounds.set(start, { end, m });
        const box = [Math.max(0, m.px0 - 1), Math.max(0, m.pb0 - 1),
          Math.min(W, m.px0 + m.w + 1), Math.min(Hh, m.pb0 + m.h + 1)];
        const probe = key && !depth && (kind === 5 || kind === 6) &&
          !settleBoxes?.some(b => box[0] < b[2] && box[2] > b[0] && box[1] < b[3] && box[3] > b[1]);
        grabs.push({ start, end, box, probe, hit: false });
      }
      start = end;
    }
    // (as glass_damage.h mb_glass_damage_plan_ex: in edges while they grow)
    for (const p of parts) { p[2] += p[0]; p[3] += p[1]; }
    let changed;
    do {
      changed = false;
      // Grow compact parts first: a bar may need its capture to cover the end of a strip. Then trim the strips, and
      // close what captures are still crossed.
      for (let pass = 0; pass < 2; pass++) {
        if (pass === 1) trimStripParts(parts);
        for (const p of parts) {
          for (const grab of grabs) {
            const g = grab.box;
            if (p[0] >= g[2] || p[2] <= g[0] || p[1] >= g[3] || p[3] <= g[1]) continue;
            if (grab.probe) {
              grab.probe = false;
              const m = grabOf(grab.start, grab.end, count, donorOf);
              const slot = underTake(grab.start, count, pieces, m, donorOf) &&
                (matchSlot ? matchSlot(m, key, grab.start) : slotSame(m, key, grab.start));
              if (slot && (matchSlot ? slot.tex : slot.bt) && (damagePinnedSlots.has(slot) || damagePinnedSlots.size < GLASS_SLOTS - MAX_DONORS - 1)) {
                damagePinnedSlots.add(slot);
                damageHits.set(grab.start, slot);
                rememberCapture(grab.start, slot);
                grab.hit = true;
              } else rememberCapture(grab.start, null);
            }
            if (grab.hit || (p[0] <= g[0] && p[1] <= g[1] && p[2] >= g[2] && p[3] >= g[3])) continue;
            if (pass === 0 && !partsMergeable(p, g)) continue;
            p[0] = Math.min(p[0], g[0]); p[1] = Math.min(p[1], g[1]);
            p[2] = Math.max(p[2], g[2]); p[3] = Math.max(p[3], g[3]);
            changed = true;
          }
        }
        if (pass === 0 && changed) break;
      }
      for (let i = 0; i < parts.length; i++) {
        const a = parts[i];
        for (let j = i + 1; j < parts.length;) {
          const b = parts[j];
          if (partsMergeable(a, b)) {
            a[0] = Math.min(a[0], b[0]); a[1] = Math.min(a[1], b[1]);
            a[2] = Math.max(a[2], b[2]); a[3] = Math.max(a[3], b[3]);
            parts.splice(j, 1);
            changed = true;
          } else {
            j++;
          }
        }
      }
    } while (changed);
    for (const p of parts) { p[2] -= p[0]; p[3] -= p[1]; }
    cutOn = wasCut;
  }

  function grabLevels(m) {
    const lw = [m.w], lh = [m.h];
    for (let j = 1; j <= 3; j++) {
      lw[j] = (lw[j - 1] + 1) >> 1;
      lh[j] = (lh[j - 1] + 1) >> 1;
    }
    return [lw, lh];
  }

  function grabBlurred(m) {
    const dualCut = m.k > 0 ? 0.55 : 0.3;
    if (m.progressive || (m.contained && m.k === 0)) return lv[4];
    if (m.dualScale && m.sg <= dualCut) return lvScratch(m.k);
    return lv[m.k];
  }

  function showBlur(m, bt, bw, bh) {
    const [lw, lh] = grabLevels(m);
    const sk = m.progressive ? 0 : m.k, d = 1 << sk, sc = rtScale();
    for (let i = 0; i < 4; i++) ggb[i] = m.gb[i];
    gshape.set(m.shape);
    grad.set(m.rad);
    gn = m.n;
    gthrough = m.through ? 1 : 0;
    bdTex = bt;
    gmap[0] = sc / d / bw; gmap[1] = -sc / d / bh;
    gmap[2] = -m.px0 / d / bw; gmap[3] = (m.top - m.pb0) / d / bh;
    if (m.progressive) {
      guvc[0] = (m.visX + 0.5) / bw; guvc[1] = (m.visY + 0.5) / bh;
      guvc[2] = (m.visX + m.visW - 0.5) / bw; guvc[3] = (m.visY + m.visH - 0.5) / bh;
    } else {
      guvc[0] = 0.5 / bw; guvc[1] = 0.5 / bh; guvc[2] = (lw[sk] - 0.5) / bw; guvc[3] = (lh[sk] - 0.5) / bh;
    }
  }

  function blur2dLooks(sg, flat4, c) {
    c.fill(0);
    const k = -0.5 / (sg * sg);
    if (flat4) {
      const w1 = Math.exp(k), w2 = Math.exp(4.0 * k), w3 = Math.exp(9.0 * k);
      const W1 = 0.5 + w1, W2 = w2 + w3;
      const o1 = w1 / W1, o2 = (2.0 * w2 + 3.0 * w3) / Math.max(W2, 1e-6);
      const inv = 0.5 / (W1 + W2);
      c[0] = -o2; c[1] = -o1; c[2] = o1; c[3] = o2;
      c[4] = W2 * inv; c[5] = W1 * inv; c[6] = W1 * inv; c[7] = W2 * inv;
      c[17] = 1.0;
    } else {
      const n = Math.ceil(sg * 3.0);
      let m = 1;
      c[0] = 0.0;
      c[1] = 1.0;
      for (let i = 1; i <= n && m < 7; i += 2, m++) {
        const w1 = Math.exp((i * i) * k), w2 = Math.exp(((i + 1) * (i + 1)) * k);
        c[m * 2] = (i * w1 + (i + 1) * w2) / (w1 + w2);
        c[m * 2 + 1] = w1 + w2;
      }
      c[16] = m;
    }
  }

  function blurGlass(m) {
    const w = m.w, h = m.h, k = m.k, contained = m.contained;
    const fusedOn = H.env('INVAR_BLUR_FUSED') !== '0' && !(coldDraws && winActive === 0);
    const directCv = !!(target && cv && target === cv.fb && cv.t && k >= 1 && !m.progressive && !contained);
    ensureLevels(w, h);
    gl.disable(gl.BLEND);
    // (the copy and the passes whole, not cut to the part: a blit is cut by the scissor too)
    gl.disable(gl.SCISSOR_TEST);
    if (!directCv) {
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, target);
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, lv[0].fb);
      if (!isWebKitBrowser() && typeof gl.invalidateFramebuffer === 'function') {
        gl.invalidateFramebuffer(gl.DRAW_FRAMEBUFFER, [gl.COLOR_ATTACHMENT0]);
      }
      gl.blitFramebuffer(m.px0, m.pb0, m.px0 + w, m.pb0 + h, 0, 0, w, h, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    }
    unbindPostExtra();
    const [lw, lh] = grabLevels(m);
    if (m.dualScale) {
      if (!postPass(directCv ? cv : lv[0], lw[0], lh[0], lv[1], lw[1], lh[1], 1, 0, 0, 0, false, null, directCv ? m.px0 : 0, directCv ? m.pb0 : 0)) return;
      const wsp = (m.dualWsp > 0 ? m.dualWsp : 14.0) * rtScale();
      const wsk = wsp / 8.0;
      const wpre = 0.75 * (1.0 - 1.0 / 64.0) / 3.0 + 1.0 / 6.0;
      const wsg = Math.sqrt(Math.max(wsk * wsk - wpre, 0.0));
      if (k === 1 && wsg >= MB_X4_SG && fusedOn) {
        if (!postPass(lv[1], lw[1], lh[1], lv[3], lw[3], lh[3], 8, 0, 0, 0)) return;
      } else {
        for (let j = 2; j <= 3; j++) {
          if (!postPass(lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0)) return;
        }
      }
      if (wsg > 0.3) {
        const s3 = lvScratch(3);
        if (!postPass(lv[3], lw[3], lh[3], s3, lw[3], lh[3], 6, wsg, 1, 0)) return;
        if (!postPass(s3, lw[3], lh[3], lv[3], lw[3], lh[3], 6, wsg, 0, 1)) return;
      }
      const dual = blurParams;
      dual.fill(0);
      const d3 = 1 << (3 - k);
      const tw3 = lv[3].w, th3 = lv[3].h;
      dual[16] = (lw[3] - 0.5) / tw3;
      dual[17] = (lh[3] - 0.5) / th3;
      dual[18] = 1.0 - m.dualW;
      dual[19] = k > 0 ? 0.277 : 0.0;
      dual[20] = 1.0 / (d3 * tw3); dual[21] = 1.0 / (d3 * th3);
      dual[22] = 1.0 / tw3;        dual[23] = 1.0 / th3;
      const dualCut = k > 0 ? 0.55 : 0.3;
      const sk = lvScratch(k);
      if (m.sg > dualCut) {
        if (!postPass(lv[k], lw[k], lh[k], sk, lw[k], lh[k], 2, m.sg, 1, 0)) return;
        gl.activeTexture(gl.TEXTURE3); gl.bindTexture(gl.TEXTURE_2D, lv[3].t);
        postPass(sk, lw[k], lh[k], lv[k], lw[k], lh[k], 5, m.sg, 0, 1, false, dual);
      } else {
        gl.activeTexture(gl.TEXTURE3); gl.bindTexture(gl.TEXTURE_2D, lv[3].t);
        postPass(lv[k], lw[k], lh[k], sk, lw[k], lh[k], 5, 0.0, 0, 0, false, dual);
      }
      unbindPostExtra();
      return;
    }
    if (m.progressive) {
      if (contained) {
        // (cut round, contained.h: the capture's pixels outside the cut taken from inside it first, mode 3, then back
        // in lv[0], which the levels and mode 4 read; lv[4] the levels' scratch after)
        if (!postPass(lv[0], w, h, lv[4], w, h, 3, 0, 0, 0, false, m.edge)) return;
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, lv[4].fb);
        gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, lv[0].fb);
        gl.blitFramebuffer(0, 0, w, h, 0, 0, w, h, gl.COLOR_BUFFER_BIT, gl.NEAREST);
      }
      let prevVar = 0;
      for (let j = 1; j <= k; j++) {
        const targetPx = progLevelPx(m.sp, j, k);
        const haveVar = prevVar + 0.75 * (1 << (2 * j - 2));
        const needVar = Math.max(targetPx * targetPx - haveVar, 0);
        const sgJ = Math.sqrt(needVar) / (1 << j);
        const small = lw[j] * lh[j] <= MB_BLUR_2D_PX;
        const onePass = fusedOn && sgJ > 0.3 && (small ? sgJ <= MB_BLUR_2D_SG : sgJ <= MB_BLUR_7X7_SG);
        const sj = lvScratch(j);
        if (onePass) {
          if (!postPass(lv[j - 1], lw[j - 1], lh[j - 1], sj, lw[j], lh[j], 1, 0, 0, 0)) return;
          blur2dLooks(sgJ, !small, blurParams);
          if (!postPass(sj, lw[j], lh[j], lv[j], lw[j], lh[j], 7, sgJ, 0, 0, false, blurParams)) return;
        } else {
          if (!postPass(lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0)) return;
          if (sgJ > 0.3) {
            if (!postPass(lv[j], lw[j], lh[j], sj, lw[j], lh[j], 2, sgJ, 1, 0)) return;
            if (!postPass(sj, lw[j], lh[j], lv[j], lw[j], lh[j], 2, sgJ, 0, 1)) return;
          }
        }
        prevVar = Math.max(haveVar, targetPx * targetPx);
      }
      const sc = rtScale();
      const prog = blurParams;
      prog.fill(0);
      prog[0] = m.px0 / sc; prog[1] = (m.top - m.pb0) / sc;
      prog[2] = 1 / sc; prog[3] = -1 / sc;
      for (let i = 0; i < 4; i++) { prog[4 + i] = m.fade[i]; prog[8 + i] = m.fadex[i]; }
      prog[12] = m.sp; prog[13] = k;
      for (let j = 0; j < 4; j++) {
        const dj = 1 << j, tw = lv[j].w, th = lv[j].h;
        prog[16 + j * 4 + 0] = 1 / (dj * tw);
        prog[16 + j * 4 + 1] = 1 / (dj * th);
        prog[16 + j * 4 + 2] = (lw[j] - 0.5) / tw;
        prog[16 + j * 4 + 3] = (lh[j] - 0.5) / th;
      }
      gl.activeTexture(gl.TEXTURE1); gl.bindTexture(gl.TEXTURE_2D, lv[1].t);
      gl.activeTexture(gl.TEXTURE2); gl.bindTexture(gl.TEXTURE_2D, lv[2].t);
      gl.activeTexture(gl.TEXTURE3); gl.bindTexture(gl.TEXTURE_2D, lv[3].t);
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(m.visX, m.visY, m.visW, m.visH);
      postPass(lv[0], w, h, lv[4], w, h, 4, 0, 0, 0, false, prog);
      gl.disable(gl.SCISSOR_TEST);
      unbindPostExtra();
      return;
    }
    if (contained) {
      if (!postPass(lv[0], w, h, lv[4], w, h, 3, 0, 0, 0, false, m.edge)) return;
    }
    if (k >= 2 && !contained && m.sg > 0.3 && (k >= 3 || m.sg >= MB_X4_SG) && fusedOn) {
      if (!postPass(directCv ? cv : lv[0], lw[0], lh[0], lv[2], lw[2], lh[2], 8, 0, 0, 0, false, null, directCv ? m.px0 : 0, directCv ? m.pb0 : 0)) return;
      for (let j = 3; j <= k; j++) {
        if (!postPass(lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0)) return;
      }
    } else {
      for (let j = 1; j <= k; j++) {
        const useCv = j === 1 && directCv;
        if (!postPass(useCv ? cv : (j === 1 && contained ? lv[4] : lv[j - 1]), lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, false, null, useCv ? m.px0 : 0, useCv ? m.pb0 : 0)) return;
      }
    }
    if (m.sg > 0.3) {
      const from = grabBlurred(m), tmp = contained && k === 0 ? lv[0] : lvScratch(k);
      if (!postPass(from, lw[k], lh[k], tmp, lw[k], lh[k], 2, m.sg, 1, 0)) return;
      postPass(tmp, lw[k], lh[k], from, lw[k], lh[k], 2, m.sg, 0, 1);
    }
  }

  // The box instance `i` (the first of its run of one capture, `run`) reaches, as far as a capture behind it would see
  // it: x0 y0 x1 y1 into `out` at `o` (unbounded where it is rotated liquid that merges).
  function reachBox(i, run, out, o) {
    const b = i * INST;
    const kind = Math.round(f32[b + 5]);
    const angle = kind === 17 ? 0 : f32[b + 32];
    if (angle !== 0 && kind === 6 && (f32[b + 23] > 0 || f32[run * INST + 23] > 0)) {
      out[o] = -Infinity; out[o + 1] = -Infinity; out[o + 2] = Infinity; out[o + 3] = Infinity;
      return;
    }
    let e = (kind === 2 || kind === 14 || kind === 15) ? Math.abs(f32[b + 7]) * 3 + (kind === 2 && f32[b + 20] <= -2.5 ? 14 : 2) : 1;
    const tail05 = (kind === 0 || kind === 5) && f32[b + 21] === 0 && f32[b + 22] === 0 && f32[b + 23] < -0.5;
    if (kind === 6) e = Math.max(f32[b + 23], f32[run * INST + 23], 0) + (f32[b + 23] <= -2.5 ? 14 : (f32[b + 23] < -0.5 ? 9 : 2));
    else if (tail05) e = f32[b + 23] <= -2.5 ? 14 : 9;
    e += 1;
    const rx0 = Math.min(f32[b], f32[b] + f32[b + 2]) - e;
    const rx1 = Math.max(f32[b], f32[b] + f32[b + 2]) + e;
    const ry0 = Math.min(f32[b + 1], f32[b + 1] + f32[b + 3]) - e;
    const ry1 = Math.max(f32[b + 1], f32[b + 1] + f32[b + 3]) + e;
    let x0 = rx0, x1 = rx1, y0 = ry0, y1 = ry1;
    if (angle !== 0) {
      const c = Math.cos(angle), s = Math.sin(angle);
      const ox = f32[b + 33], oy = f32[b + 34];
      const dx0 = rx0 - ox, dx1 = rx1 - ox, dy0 = ry0 - oy, dy1 = ry1 - oy;
      const ax0 = ox + c * dx0 - s * dy0, ay0 = oy + s * dx0 + c * dy0;
      const ax1 = ox + c * dx1 - s * dy0, ay1 = oy + s * dx1 + c * dy0;
      const ax2 = ox + c * dx0 - s * dy1, ay2 = oy + s * dx0 + c * dy1;
      const ax3 = ox + c * dx1 - s * dy1, ay3 = oy + s * dx1 + c * dy1;
      x0 = Math.min(ax0, ax1, ax2, ax3) - 1;
      x1 = Math.max(ax0, ax1, ax2, ax3) + 1;
      y0 = Math.min(ay0, ay1, ay2, ay3) - 1;
      y1 = Math.max(ay0, ay1, ay2, ay3) + 1;
    }
    if (kind !== 14 && kind !== 15 && (angle === 0 || f32[b + 35] > 0.5)) {
      const cb = (kind === 6 && (f32[b + 23] > 0 || f32[run * INST + 23] > 0)) ? run * INST : b;
      if (f32[cb + 16] > x0) x0 = f32[cb + 16];
      if (f32[cb + 17] > y0) y0 = f32[cb + 17];
      if (f32[cb + 18] < x1) x1 = f32[cb + 18];
      if (f32[cb + 19] < y1) y1 = f32[cb + 19];
      // (the rect of its rounded shape, a point round it for its covered edge: groups.h mb_inst_round_box)
      if (f32[cb + 24] > 0 || f32[cb + 25] > 0 || f32[cb + 26] > 0 || f32[cb + 27] > 0) {
        if (f32[cb + 60] - 1 > x0) x0 = f32[cb + 60] - 1;
        if (f32[cb + 61] - 1 > y0) y0 = f32[cb + 61] - 1;
        if (f32[cb + 62] + 1 < x1) x1 = f32[cb + 62] + 1;
        if (f32[cb + 63] + 1 < y1) y1 = f32[cb + 63] + 1;
      }
      if (f32[cb + 44] > 0 || f32[cb + 45] > 0 || f32[cb + 46] > 0 || f32[cb + 47] > 0) {
        if (f32[cb + 40] - 1 > x0) x0 = f32[cb + 40] - 1;
        if (f32[cb + 41] - 1 > y0) y0 = f32[cb + 41] - 1;
        if (f32[cb + 42] + 1 < x1) x1 = f32[cb + 42] + 1;
        if (f32[cb + 43] + 1 < y1) y1 = f32[cb + 43] + 1;
      }
      if (x1 <= x0 || y1 <= y0) {
        out[o] = 1e9; out[o + 1] = 1e9; out[o + 2] = -1e9; out[o + 3] = -1e9;
        return;
      }
    }
    out[o] = x0; out[o + 1] = y0; out[o + 2] = x1; out[o + 3] = y1;
  }
  const reachOne = new Float64Array(4);
  function reaches(i, run, g) {
    reachBox(i, run, reachOne, 0);
    return reachOne[2] > g[0] && reachOne[0] < g[2] && reachOne[3] > g[1] && reachOne[1] < g[3];
  }

  // What of the frame's instances its captures look up again and again, worked out once a frame, as the first of them
  // asks (frameIndex): each instance's kind and the box it reaches (reachBox, of its run of one capture: frameBoxes,
  // as a capture is first drawn), the glass and adaptive instances that widen what a capture depends on (underTake),
  // the holes (kind 9: grabOf's `through`), each capture's instances in order, and what each capture reaches as
  // underTake widens by it (fix.ext, as asked).
  // Made again as f32 holds another frame (f32Gen, moved on as one is written into it) or is another array (a layer's).
  // A capture once looked over every instance before it, its glass's every instance and every hole each: ten captures
  // over a canvas of 17k instances went over it a hundred times a frame.
  let f32Gen = 0;
  const fix = { f32: null, gen: -1, n: -1, sc: -1, kind: new Int32Array(0), box: new Float64Array(0), boxed: false,
    wide: new Int32Array(0), wideN: 0, holes: new Int32Array(0), holesN: 0, tidAt: new Map(), ext: new Map() };
  function frameIndexFree() {
    fix.f32 = null; fix.gen = -1; fix.n = -1; fix.sc = -1;
    fix.kind = new Int32Array(0); fix.box = new Float64Array(0); fix.wide = new Int32Array(0); fix.holes = new Int32Array(0);
    fix.tidAt.clear(); fix.ext.clear();
  }
  function frameIndex(n) {
    if (fix.f32 === f32 && fix.gen === f32Gen && fix.n === n) return fix;
    if (fix.kind.length < n) {
      const cap = Math.max(n, fix.kind.length + (fix.kind.length >> 1), 256);
      fix.kind = new Int32Array(cap); fix.box = new Float64Array(cap * 4); fix.wide = new Int32Array(cap); fix.holes = new Int32Array(cap);
    }
    const kind = fix.kind, wide = fix.wide, holes = fix.holes, tidAt = fix.tidAt;
    tidAt.clear();
    fix.ext.clear();
    fix.boxed = false;
    let wideN = 0, holesN = 0;
    for (let i = 0; i < n; i++) {
      const b = i * INST;
      const tid = f32[b + 20];
      const k = Math.round(f32[b + 5]);
      kind[i] = k;
      if (tid < 0) {
        const at = tidAt.get(tid);
        if (at) at.push(i);
        else tidAt.set(tid, [i]);
      }
      if (tid < 0 || k === 8 || k === 7 || ((k === 10 || k === 11 || k === 18) && f32[b + 23] > 0)) wide[wideN++] = i;
      if (k === 9) holes[holesN++] = i;
    }
    fix.wideN = wideN; fix.holesN = holesN;
    fix.f32 = f32; fix.gen = f32Gen; fix.n = n;
    return fix;
  }
  // The boxes the frame's instances reach (frameIndex's `box`), as the first capture drawn asks for them (underTake):
  // not for a frame whose glass is all outside the parts drawn (grabOf, sizeLevelsOnce only ask for its lists).
  function frameBoxes(ix) {
    if (ix.boxed) return ix.box;
    const box = ix.box;
    let run = 0;
    for (let i = 0; i < ix.n; i++) {
      if (i > 0 && f32[i * INST + 20] !== f32[(i - 1) * INST + 20]) run = i;
      reachBox(i, run, box, i * 4);
    }
    ix.boxed = true;
    return box;
  }
  // (whether instance `i`'s reach, frameIndex's, meets x0 y0 x1 y1 `g`)
  function boxHits(box, i, g) {
    const o = i * 4;
    return box[o + 2] > g[0] && box[o] < g[2] && box[o + 3] > g[1] && box[o + 1] < g[3];
  }
  // What the capture `tid` (its instances, frameIndex's) reaches, its margin round its instances' boxes, as underTake
  // widens by it: x0 y0 x1 y1, null where it has no box.
  function captureExt(ix, tid, count, sc, donorOf) {
    if (ix.sc !== sc || ix.donorOf !== donorOf) { ix.ext.clear(); ix.sc = sc; ix.donorOf = donorOf; }
    const had = ix.ext.get(tid);
    if (had !== undefined) return had;
    const at = ix.tidAt.get(tid);
    const firstI = at[0];
    let runEnd = firstI + 1;
    while (runEnd < count && f32[runEnd * INST + 20] === tid) {
      const ek = ix.kind[runEnd];
      if (ek === 8 || ek === 14 || ek === 15) break;
      runEnd++;
    }
    const gm = grabOf(firstI, runEnd, count, donorOf, true);
    const ext = gm ? [gm.px0 / sc, (gm.top - (gm.pb0 + gm.h)) / sc, (gm.px0 + gm.w) / sc, (gm.top - gm.pb0) / sc] : null;
    ix.ext.set(tid, ext);
    return ext;
  }

  function unstableUnder(i) {
    const tid = f32[i * INST + 20] | 0;
    const wgpu = isWgpuActive();
    if (tid > LAYER_TEX) {
      const L = layers.get(tid - LAYER_TEX);
      if (!L || !(wgpu ? (L.wgpuView && !(wgpuState && wgpuState.pendingMipTex && wgpuState.pendingMipTex.has(L.wgpuTex))) : L.tex)) return true;
      if (!wgpu && winActive !== 0) {
        const s = wins[winActive];
        const e = s && s.texs.get(tid);
        if (!e || !e.tex || e.pending) return true;
      }
      return false;
    }
    if (tid > STREAM_TEX) return true;
    if (tid > 0 && Math.round(f32[i * INST + 5]) !== 9) {
      const im = images.get(tid);
      if (!im || !(wgpu ? (im.wgpuView && !(wgpuState && wgpuState.pendingMipTex && wgpuState.pendingMipTex.has(im.wgpuTex))) : im.tex)) return true;
      if (!wgpu && winActive !== 0) {
        const s = wins[winActive];
        const e = s && s.texs.get(tid);
        if (!e || !e.tex || e.pending) return true;
      }
    }
    return false;
  }

  // What is under the capture of `m` (the glass at `start` of the frame's `count` instances, its shapes' pieces after
  // `pieces`): every instance before it that reaches what it depends on (its box, widened by the glass and adaptive
  // instances before it that reach that: what they show depends on what is behind them too), into underIdx, and the
  // rows of pieces the shapes of them read, into underRows; false where some of it is not drawn as it will be (an
  // image still to come), when nothing of it may be kept. Nothing is copied: a slot compares with it where it is.
  function underTake(start, count, pieces, m, donorOf = null) {
    const sc = rtScale();
    const dep = underDep;
    dep[0] = m.px0 / sc;
    dep[1] = (m.top - (m.pb0 + m.h)) / sc;
    dep[2] = (m.px0 + m.w) / sc;
    dep[3] = (m.top - m.pb0) / sc;
    const ix = frameIndex(count);
    const box = frameBoxes(ix), kind = ix.kind, wide = ix.wide;
    const seenTids = [];
    let converged = false;
    for (let pass = 0; pass < 32; pass++) {
      let grew = false;
      const fwd = (pass & 1) === 1;
      for (let w = fwd ? 0 : ix.wideN - 1; fwd ? w < ix.wideN : w >= 0; w += fwd ? 1 : -1) {
        const i = wide[w];
        if (i >= start) continue;
        if (!boxHits(box, i, dep)) continue;
        const bi = i * INST;
        const tid = f32[bi + 20];
        if (tid < 0) {
          if (seenTids.indexOf(tid) >= 0) continue;
          if (seenTids.length >= 32) return false;
          seenTids.push(tid);
          const ext = captureExt(ix, tid, count, sc, donorOf);
          if (ext) {
            if (ext[0] < dep[0]) { dep[0] = ext[0]; grew = true; }
            if (ext[1] < dep[1]) { dep[1] = ext[1]; grew = true; }
            if (ext[2] > dep[2]) { dep[2] = ext[2]; grew = true; }
            if (ext[3] > dep[3]) { dep[3] = ext[3]; grew = true; }
          }
        } else if (kind[i] === 8) {
          let cn = Math.round(f32[bi + 12]);
          if (cn < 0) cn = 0;
          if (i + 1 + cn > start) cn = start - i - 1;
          for (let j = i + 1; j <= i + cn; j++) {
            const kj = kind[j];
            const bj = j * INST;
            if (kj === 7 && f32[bj + 23] < 0) {
              const [cx, cy, hx, hy] = bareTextBox(f32, bj);
              if (cx - hx < dep[0]) { dep[0] = cx - hx; grew = true; }
              if (cy - hy < dep[1]) { dep[1] = cy - hy; grew = true; }
              if (cx + hx > dep[2]) { dep[2] = cx + hx; grew = true; }
              if (cy + hy > dep[3]) { dep[3] = cy + hy; grew = true; }
            } else if (kj === 7 || ((kj === 10 || kj === 11 || kj === 18) && f32[bj + 23] > 0)) {
              const rad = f32[bj + 23] + 4;
              if (f32[bj + 21] - rad < dep[0]) { dep[0] = f32[bj + 21] - rad; grew = true; }
              if (f32[bj + 22] - rad < dep[1]) { dep[1] = f32[bj + 22] - rad; grew = true; }
              if (f32[bj + 21] + rad > dep[2]) { dep[2] = f32[bj + 21] + rad; grew = true; }
              if (f32[bj + 22] + rad > dep[3]) { dep[3] = f32[bj + 22] + rad; grew = true; }
            }
          }
        } else if (kind[i] === 7 && f32[bi + 23] < 0) {
          const [cx, cy, hx, hy] = bareTextBox(f32, bi);
          if (cx - hx < dep[0]) { dep[0] = cx - hx; grew = true; }
          if (cy - hy < dep[1]) { dep[1] = cy - hy; grew = true; }
          if (cx + hx > dep[2]) { dep[2] = cx + hx; grew = true; }
          if (cy + hy > dep[3]) { dep[3] = cy + hy; grew = true; }
        } else {
          const rad = f32[bi + 23] + 4;
          const ex0 = f32[bi + 21] - rad, ey0 = f32[bi + 22] - rad;
          const ex1 = f32[bi + 21] + rad, ey1 = f32[bi + 22] + rad;
          if (ex0 < dep[0]) { dep[0] = ex0; grew = true; }
          if (ey0 < dep[1]) { dep[1] = ey0; grew = true; }
          if (ex1 > dep[2]) { dep[2] = ex1; grew = true; }
          if (ey1 > dep[3]) { dep[3] = ey1; grew = true; }
        }
      }
      if (!grew) { converged = true; break; }
    }
    if (!converged) return false;
    if (underIdx.length < start) underIdx = new Int32Array(Math.max(start, underIdx.length * 2));
    const rowsAll = count - pieces;
    let inBlur = 0, blurHit = false;
    let picked = 0, rowsN = 0, floats = 0;
    for (let i = 0; i < start; i++) {
      const k = kind[i];
      if (k === 8) {
        let cn = Math.round(f32[i * INST + 12]);
        if (cn < 0) cn = 0;
        if (i + 1 + cn > start) cn = start - i - 1;
        if (blurHit || boxHits(box, i, dep)) {
          for (let j = i; j <= i + cn; j++) {
            if (unstableUnder(j)) return false;
            underIdx[picked++] = j;
            floats += INST;
          }
        }
        i += cn;
        continue;
      }
      if (k === 14) {
        if (inBlur === 0) blurHit = boxHits(box, i, dep);
        inBlur++;
      }
      const hit = blurHit || boxHits(box, i, dep);
      if (k === 15 && inBlur > 0) {
        if (--inBlur === 0) blurHit = false;
      }
      if (!hit) continue;
      if (unstableUnder(i)) return false;
      underIdx[picked++] = i;
      floats += INST;
    }
    // (each row once: the shapes' runs of rows in order, those that meet or touch made one; shapes that share their
    // pieces would otherwise have the slot keep and compare the same rows once each)
    rowsN = rowsMerged(rowsN);
    for (let r = 0; r < rowsN; r += 2) floats += (underRows[r + 1] - underRows[r]) * INST;
    underNowN = floats;
    underPicked = picked;
    underRowsN = rowsN;
    return true;
  }

  function grabSame(a, b) {
    if (a.px0 !== b.px0 || a.pb0 !== b.pb0 || a.w !== b.w || a.h !== b.h || a.top !== b.top ||
        a.k !== b.k || a.contained !== b.contained || a.progressive !== b.progressive || a.dualScale !== b.dualScale || a.dualW !== b.dualW || a.dualWsp !== b.dualWsp || a.n !== b.n || a.through !== b.through ||
        a.visX !== b.visX || a.visY !== b.visY || a.visW !== b.visW || a.visH !== b.visH ||
        a.sg !== b.sg || a.sp !== b.sp) return false;
    for (let i = 0; i < 4; i++) if (a.gb[i] !== b.gb[i]) return false;
    for (let i = 0; i < a.n * 4; i++) if (a.shape[i] !== b.shape[i]) return false;
    for (let i = 0; i < a.n * 4; i++) if (a.rad[i] !== b.rad[i]) return false;
    if (a.contained) {
      for (let i = 0; i < 36; i++) if (a.edge[i] !== b.edge[i]) return false;
    }
    if (a.progressive) {
      for (let i = 0; i < 4; i++) if (a.fade[i] !== b.fade[i] || a.fadex[i] !== b.fadex[i]) return false;
    }
    return true;
  }

  // underRows' first `n` ([first, end) pairs) in order of their first, those that overlap or touch joined: how many
  // are left
  function rowsMerged(n) {
    if (n <= 2) return n;
    let ordered = true;
    for (let r = 2; r < n; r += 2) if (underRows[r] <= underRows[r - 1]) { ordered = false; break; }
    if (ordered) return n;
    const pairs = [];
    for (let r = 0; r < n; r += 2) pairs.push([underRows[r], underRows[r + 1]]);
    pairs.sort((a, b) => a[0] - b[0] || a[1] - b[1]);
    let k = 0;
    for (const [a, b] of pairs) {
      if (k > 0 && a <= underRows[k - 1]) {
        if (b > underRows[k - 1]) underRows[k - 1] = b;
      } else {
        underRows[k++] = a;
        underRows[k++] = b;
      }
    }
    return k;
  }

  function grabShiftSame(s, m, start, sc) {
    if (H.env('INVAR_GLASS_SHIFT') === '0') return null;
    const g = s.grab;
    if (!g || g.contained || m.contained || g.progressive || m.progressive) return null;
    if (g.w !== m.w || g.h !== m.h || g.top !== m.top ||
        g.visX !== m.visX || g.visY !== m.visY || g.visW !== m.visW || g.visH !== m.visH ||
        g.k !== m.k || g.dualScale !== m.dualScale || g.dualW !== m.dualW || g.dualWsp !== m.dualWsp ||
        g.n !== m.n || g.through !== m.through || g.sg !== m.sg || g.sp !== m.sp) return null;
    const a = start * INST;
    if (s.gkind !== f32[a + 5] || s.gw !== f32[a + 2] || s.gh !== f32[a + 3]) return null;
    const dx = f32[a] - s.gx, dy = f32[a + 1] - s.gy;
    if (dx === 0 && dy === 0) return null;
    if (!(sc > 0)) return null;
    const dpx = dx * sc, dpb = -dy * sc;
    const rx = Math.round(dpx), rb = Math.round(dpb);
    if (Math.abs(dpx - rx) > 1 / 256 || Math.abs(dpb - rb) > 1 / 256) return null;
    if (m.px0 - g.px0 !== rx || m.pb0 - g.pb0 !== rb) return null;
    const eps = 1e-4;
    if (Math.abs(m.gb[0] - (g.gb[0] + dx)) > eps || Math.abs(m.gb[2] - (g.gb[2] + dx)) > eps ||
        Math.abs(m.gb[1] - (g.gb[1] + dy)) > eps || Math.abs(m.gb[3] - (g.gb[3] + dy)) > eps) return null;
    for (let i = 0; i < m.n; i++) {
      const o = i * 4;
      if (Math.abs(m.shape[o] - (g.shape[o] + dx)) > eps || Math.abs(m.shape[o + 1] - (g.shape[o + 1] + dy)) > eps ||
          m.shape[o + 2] !== g.shape[o + 2] || m.shape[o + 3] !== g.shape[o + 3]) return null;
      for (let c = 0; c < 4; c++) if (m.rad[o + c] !== g.rad[o + c]) return null;
    }
    return [dx, dy];
  }
  function instInked(b) {
    const k = Math.round(f32[b + 5]);
    if (k === 7) return true;
    const p3 = f32[b + 23];
    if ((k === 10 || k === 11 || k === 18) && p3 > 0) return true;
    if (k === 0 && p3 < 0) {
      const tail = f32[b + 21] === 0 && f32[b + 22] === 0 && p3 < -0.5 && p3 > -2.5;
      return !tail;
    }
    return false;
  }
  function isStillSolidGround(b, bx0, by0, bx1, by1) {
    if (Math.round(f32[b + 5]) !== 0) return false;
    if (!(f32[b + 2] >= 0 && f32[b + 3] >= 0 && f32[b + 6] <= 0 && f32[b + 11] >= 1)) return false;
    if (f32[b + 4] !== 0 || f32[b + 20] !== 0 || f32[b + 21] !== 0 || f32[b + 22] !== 0 || f32[b + 23] !== 0 ||
        f32[b + 32] !== 0 || f32[b + 36] !== 0 || f32[b + 37] !== 0 || f32[b + 38] !== 0 || f32[b + 39] !== 0 ||
        f32[b + 53] !== 0 || f32[b + 55] !== 0 || f32[b + 57] !== 0 || f32[b + 59] !== 0) return false;
    if (f32[b + 24] < 0 || f32[b + 25] < 0 || f32[b + 26] < 0 || f32[b + 27] < 0 ||
        f32[b + 44] < 0 || f32[b + 45] < 0 || f32[b + 46] < 0 || f32[b + 47] < 0) return false;
    if (f32[b] > bx0 || f32[b + 1] > by0 || f32[b] + f32[b + 2] < bx1 || f32[b + 1] + f32[b + 3] < by1) return false;
    if (f32[b + 16] > bx0 || f32[b + 17] > by0 || f32[b + 18] < bx1 || f32[b + 19] < by1) return false;
    const rclip1On = f32[b + 60] !== 0 || f32[b + 61] !== 0 || f32[b + 62] !== 0 || f32[b + 63] !== 0 ||
      f32[b + 24] > 0 || f32[b + 25] > 0 || f32[b + 26] > 0 || f32[b + 27] > 0;
    if (rclip1On) {
      const r1 = Math.max(f32[b + 24], f32[b + 25], f32[b + 26], f32[b + 27]);
      const reach1 = r1 > 0 ? 1.75 * r1 + 1.0 : 0;
      if (f32[b + 60] > bx0 - reach1 || f32[b + 61] > by0 - reach1 ||
          f32[b + 62] < bx1 + reach1 || f32[b + 63] < by1 + reach1) return false;
    }
    const r2 = Math.max(f32[b + 44], f32[b + 45], f32[b + 46], f32[b + 47]);
    if (r2 > 0) {
      const reach2 = 1.75 * r2 + 1.0;
      if (f32[b + 40] > bx0 - reach2 || f32[b + 41] > by0 - reach2 ||
          f32[b + 42] < bx1 + reach2 || f32[b + 43] < by1 + reach2) return false;
    }
    return true;
  }
  function shiftClipEq(b, kept, off, rectBase, radBase, dx, dy, dep0, dep1, dep2, dep3, strict) {
    const eps = 1e-4;
    let r = 0;
    if (radBase >= 0) {
      for (let q = 0; q < 4; q++) {
        const ur = f32[b + radBase + q], sr = kept[off + radBase + q];
        if (ur !== sr) return false;
        if (ur < 0) strict = true;
        if (ur > r) r = ur;
      }
    }
    const reach = r > 0 ? 1.75 * r + 1.0 : 0;
    for (let q = 0; q < 4; q++) {
      const cur = f32[b + rectBase + q], prev = kept[off + rectBase + q];
      const d = (q & 1) ? dy : dx;
      if (Math.abs(prev) >= 1e8) {
        if (cur !== prev) return false;
        continue;
      }
      if (Math.abs(cur - (prev + d)) <= eps) continue;
      if (strict || cur !== prev) return false;
      const dep = q === 0 ? dep0 : q === 1 ? dep1 : q === 2 ? dep2 : dep3;
      if (q < 2 ? !(cur <= dep - reach) : !(cur >= dep + reach)) return false;
    }
    return true;
  }
  function blurLayerBounds(arr, bi, sigma, sc, tw, th) {
    const sf = Math.fround(sc);
    const margin = sigma > 0 ? Math.fround(Math.ceil(Math.fround(3 * sigma)) + 2) : 0;
    const mp = Math.fround(margin * sf);
    // Round the origin and padded extent separately, as in the native hosts.
    const x = Math.fround(arr[bi] * sf), y = Math.fround(arr[bi + 1] * sf);
    const wm = Math.fround(Math.fround(arr[bi + 2] + margin) * sf);
    const hm = Math.fround(Math.fround(arr[bi + 3] + margin) * sf);
    const px0 = Math.max(0, Math.floor(x - mp));
    const py0 = Math.max(0, Math.floor(y - mp));
    const px1 = Math.min(tw, Math.ceil(x + wm));
    const py1 = Math.min(th, Math.ceil(y + hm));
    return [px0, py0, px1, py1];
  }
  function underShiftSame(kept, refs, start, dx, dy, m, g, sc, tw, th) {
    const eps = 1e-4;
    // Include both captures and the full area their adaptive content samples.
    const dep0 = Math.min(m.px0 / sc, g.px0 / sc, underDep[0], underDep[0] - dx);
    const dep1 = Math.min((m.top - m.pb0 - m.h) / sc, (g.top - g.pb0 - g.h) / sc, underDep[1], underDep[1] - dy);
    const dep2 = Math.max((m.px0 + m.w) / sc, (g.px0 + g.w) / sc, underDep[2], underDep[2] - dx);
    const dep3 = Math.max((m.top - m.pb0) / sc, (g.top - g.pb0) / sc, underDep[3], underDep[3] - dy);
    const rx = m.px0 - g.px0, ry = g.pb0 - m.pb0;
    let inBlur = 0;
    let off = 0;
    for (let p = 0; p < underPicked; p++) {
      const b = underIdx[p] * INST;
      const tid = f32[b + 20];
      if (refs && refs[p]) {
        if (!(tid < 0) || tid === f32[start * INST + 20] || captureKeys.get(tid) !== refs[p]) return false;
      }
      let exact = true;
      for (let j = 0; j < INST; j++) {
        if (j === 20 && refs && refs[p]) continue;
        if (kept[off + j] !== f32[b + j]) { exact = false; break; }
      }
      const kind = Math.round(f32[b + 5]);
      if (kind === 15 && inBlur > 0) inBlur--;
      if (exact) {
        if (inBlur > 0 || !isStillSolidGround(b, dep0, dep1, dep2, dep3)) return false;
        off += INST;
        continue;
      }
      if (kind === 17) return false;
      if (kind === 14) {
        const cur = blurLayerBounds(f32, b, Math.abs(f32[b + 7]), sc, tw, th);
        const prev = blurLayerBounds(kept, off, Math.abs(kept[off + 7]), sc, tw, th);
        if (cur[0] - prev[0] !== rx || cur[2] - prev[2] !== rx ||
            cur[1] - prev[1] !== ry || cur[3] - prev[3] !== ry) return false;
      }
      const localClip = f32[b + 32] !== 0 && f32[b + 35] <= 0.5;
      const strictClip = localClip || inBlur > 0 || kind === 14;
      const inked = instInked(b);
      const uRclip1On = f32[b + 60] !== 0 || f32[b + 61] !== 0 || f32[b + 62] !== 0 || f32[b + 63] !== 0;
      const sRclip1On = kept[off + 60] !== 0 || kept[off + 61] !== 0 || kept[off + 62] !== 0 || kept[off + 63] !== 0;
      const uRclip2On = f32[b + 44] !== 0 || f32[b + 45] !== 0 || f32[b + 46] !== 0 || f32[b + 47] !== 0;
      const sRclip2On = kept[off + 44] !== 0 || kept[off + 45] !== 0 || kept[off + 46] !== 0 || kept[off + 47] !== 0;
      if (uRclip1On !== sRclip1On || uRclip2On !== sRclip2On) return false;
      for (let j = 0; j < INST; j++) {
        if (j === 20 && refs && refs[p]) continue;
        const prev = kept[off + j], cur = f32[b + j];
        if (j === 0) {
          if (Math.abs(cur - (prev + dx)) > eps) return false;
        } else if (j === 1) {
          if (Math.abs(cur - (prev + dy)) > eps) return false;
        } else if (j === 16) {
          if (!shiftClipEq(b, kept, off, 16, -1, dx, dy, dep0, dep1, dep2, dep3, strictClip)) return false;
        } else if (j === 17 || j === 18 || j === 19) {
          continue;
        } else if (j === 40) {
          if (uRclip2On) {
            if (!shiftClipEq(b, kept, off, 40, 44, dx, dy, dep0, dep1, dep2, dep3, strictClip)) return false;
          } else {
            for (let q = 0; q < 4; q++) {
              const d = (q & 1) ? dy : dx;
              if (f32[b + 40 + q] !== kept[off + 40 + q] && Math.abs(f32[b + 40 + q] - (kept[off + 40 + q] + d)) > eps) return false;
            }
          }
        } else if (j === 41 || j === 42 || j === 43) {
          continue;
        } else if (j === 60) {
          if (uRclip1On && !shiftClipEq(b, kept, off, 60, 24, dx, dy, dep0, dep1, dep2, dep3, strictClip)) return false;
        } else if (j === 61 || j === 62 || j === 63) {
          continue;
        } else if (j === 33 || j === 34) {
          const d = j === 33 ? dx : dy;
          if (f32[b + 32] !== 0) {
            if (Math.abs(cur - (prev + d)) > eps) return false;
          } else if (cur !== prev && Math.abs(cur - (prev + d)) > eps) {
            return false;
          }
        } else if (j === 52 || j === 54 || j === 56 || j === 58) {
          const d = (j === 56 || j === 58) ? dx : dy;
          if (f32[b + j + 1] !== 0 || kept[off + j + 1] !== 0) {
            if (Math.abs(cur - (prev + d)) > eps) return false;
          } else if (cur !== prev) {
            return false;
          }
        } else if (inked && j === 21) {
          if (Math.abs(cur - (prev + dx)) > eps) return false;
        } else if (inked && j === 22) {
          if (Math.abs(cur - (prev + dy)) > eps) return false;
        } else if (cur !== prev) {
          return false;
        }
      }
      if (kind === 14) inBlur++;
      off += INST;
    }
    for (let r = 0; r < underRowsN; r += 2) {
      const b0 = underRows[r] * INST, b1 = underRows[r + 1] * INST;
      for (let j = b0; j < b1; j++) if (kept[off++] !== f32[j]) return false;
    }
    return true;
  }
  // A slot that holds the blur of what is under `m` now (underTake), `key` its target's size, scale and ground: its
  // copy compared with the frame's where that is (f32), the first difference ending it (as a moved canvas has one in
  // its first moved instance under the glass).
  function slotSame(m, key, start) {
    const curP3 = surfaceGamutP3 ? 1 : 0;
    for (let i = 0; i < GLASS_SLOTS; i++) {
      const s = glassSlots[i];
      if (!s.valid || s.gamutP3 !== curP3 || s.underN !== underNowN || s.picked !== underPicked) continue;
      let eq = true;
      for (let j = 0; j < 6; j++) if (s.key[j] !== key[j]) { eq = false; break; }
      if (!eq || !grabSame(s.grab, m)) continue;
      if (underSame(s.under, s.refs, start)) return s;
    }
    for (let i = 0; i < GLASS_SLOTS; i++) {
      const s = glassSlots[i];
      if (!s.valid || s.gamutP3 !== curP3 || s.underN !== underNowN || s.picked !== underPicked) continue;
      let eq = true;
      for (let j = 0; j < 6; j++) if (s.key[j] !== key[j]) { eq = false; break; }
      if (!eq) continue;
      const shift = grabShiftSame(s, m, start, key[2]);
      if (shift && underShiftSame(s.under, s.refs, start, shift[0], shift[1], m, s.grab, key[2], key[0], key[1])) return s;
    }
    return null;
  }
  // (whether `kept`, a slot's copy, is what is under the capture now: the instances underIdx says, then underRows' rows)
  function underSame(kept, refs, start) {
    let off = 0;
    for (let p = 0; p < underPicked; p++) {
      const b = underIdx[p] * INST;
      const tid = f32[b + 20];
      if (refs && refs[p]) {
        if (!(tid < 0) || tid === f32[start * INST + 20] || captureKeys.get(tid) !== refs[p]) return false;
        for (let j = 0; j < INST; j++) if (j !== 20 && kept[off + j] !== f32[b + j]) return false;
      } else {
        for (let j = 0; j < INST; j++) if (kept[off + j] !== f32[b + j]) return false;
      }
      off += INST;
    }
    for (let r = 0; r < underRowsN; r += 2) {
      const b0 = underRows[r] * INST, b1 = underRows[r + 1] * INST;
      for (let j = b0; j < b1; j++) if (kept[off++] !== f32[j]) return false;
    }
    return true;
  }

  // Donors (pure progressive frosted glass, a scroll edge's): bare adaptive words drawn after a liquid capsule whose own
  // capture they would otherwise widen to their whole box (grabOf) take what is behind them from the capture of a donor
  // drawn before that capsule, wholly unoccluded since, whose visible box holds both their rect and the box they sample
  // (computeDonorPlan, once a frame: donorOf[i] the donor's capture id, 0 none); its slot kept pinned while they draw
  // (donorPinnedSlots) so captures after it do not take it.
  const MAX_DONORS = 16;
  let donorOfBuf = new Int32Array(0);
  const donorEligTids = new Set();
  const donorPinnedSlots = new Set();
  const damagePinnedSlots = new Set();
  const damageHits = new Map();
  const damageBounds = new Map();
  function outsideCut(m, pad) {
    return m.px0 + m.w + pad <= cut[0] || m.px0 >= cut[0] + cut[2] + pad ||
      m.pb0 + m.h + pad <= cut[1] || m.pb0 >= cut[1] + cut[3] + pad;
  }
  let donorDelegatedCount = 0;
  let donorPlanReady = false;
  let lastCapturedSlotIdx = -1;

  function computeDonorPlan(count, vpW, vpH, sc) {
    donorEligTids.clear();
    donorDelegatedCount = 0;
    if (count <= 0) return 0;
    if (donorOfBuf.length < count) donorOfBuf = new Int32Array(count);
    donorOfBuf.fill(0, 0, count);
    const topTidCounts = new Map();
    // (whether any pure progressive frosted glass could be a donor at all: none, and no words are served by one)
    let anyDonor = false;
    for (let k = 0; k < count; ) {
      const ko = k * INST;
      const kk = Math.round(f32[ko + 5]);
      if (kk === 8) {
        let cn = Math.round(f32[ko + 12]);
        if (cn < 0) cn = 0;
        if (k + 1 + cn > count) cn = count - k - 1;
        k += 1 + cn;
        continue;
      }
      const t = f32[ko + 20] | 0;
      if (t < 0) {
        topTidCounts.set(t, (topTidCounts.get(t) || 0) + 1);
        if (kk === 5 && f32[ko + 22] < -0.5) anyDonor = true;
      }
      k++;
    }
    if (!anyDonor) return 0;
    const elig = [];
    let curGlassStart = -1, curGlassKind = 0, curGlassTid = 0, curGlassMargin = 0;
    const pad = 1.0 / (sc > 0 ? sc : 1.0);
    for (let i = 0; i < count; ) {
      const o = i * INST;
      const kind = Math.round(f32[o + 5]);
      if (kind === 8) {
        let childN = Math.round(f32[o + 12]);
        if (childN < 0) childN = 0;
        if (i + 1 + childN > count) childN = count - i - 1;
        i += 1 + childN;
        continue;
      }
      const tid = f32[o + 20] | 0;
      if (tid < 0 && kind === 5 && f32[o + 22] < -0.5 && elig.length < MAX_DONORS &&
          f32[o + 11] <= 0.001 && f32[o + 15] >= 0.999 && Math.abs(f32[o + 6] - 1.0) <= 0.001 &&
          f32[o + 12] === 0 && f32[o + 13] === 0 && f32[o + 14] === 0 && f32[o + 32] === 0 &&
          f32[o + 24] === 0 && f32[o + 25] === 0 && f32[o + 26] === 0 && f32[o + 27] === 0 &&
          f32[o + 44] === 0 && f32[o + 45] === 0 && f32[o + 46] === 0 && f32[o + 47] === 0 &&
          f32[o + 4] === 0 && f32[o + 36] === 0 && f32[o + 37] === 0 && f32[o + 38] === 0 && f32[o + 39] === 0) {
        const vx0 = Math.max(f32[o], f32[o + 16]), vy0 = Math.max(f32[o + 1], f32[o + 17]);
        const vx1 = Math.min(f32[o] + f32[o + 2], f32[o + 18]), vy1 = Math.min(f32[o + 1] + f32[o + 3], f32[o + 19]);
        if (vx1 > vx0 && vy1 > vy0 && topTidCounts.get(tid) === 1) {
          elig.push({ idx: i, tid, vx0, vy0, vx1, vy1 });
          donorEligTids.add(tid);
        }
      }
      if ((kind === 5 || kind === 6) && tid < 0) {
        let gMargin = 0;
        if (kind === 6) {
          const rawBlur = f32[o + 7] < 0 ? 0 : Math.abs(f32[o + 7]);
          const isClearLiq = (f32[o + 7] >= -0.001 && f32[o + 7] <= 0.1 && f32[o + 11] < 0.12);
          const blur = (isClearLiq && f32[o + 11] > 0.01 && rawBlur < 0.1) ? 1.2 : rawBlur;
          const clearRs = (Math.abs(f32[o + 7]) < 0.01 && f32[o + 11] > 0.005 && f32[o + 11] < 0.31) ? 2.20 : 1.0;
          gMargin = 3.0 * blur + f32[o + 21] * clearRs * (1.0 + Math.abs(f32[o + 22])) + Math.max(f32[o + 23], 0) + 2.0;
        }
        if (tid !== curGlassTid) {
          curGlassStart = i;
          curGlassKind = kind;
          curGlassTid = tid;
          curGlassMargin = gMargin;
        } else if (kind === 6 && gMargin > curGlassMargin) {
          curGlassMargin = gMargin;
        }
      } else if ((kind === 2 || kind === 7 || kind === 10 || kind === 11 || kind === 18) && f32[o + 23] < 0 && f32[o + 32] === 0 &&
                 curGlassKind === 6 && elig.length > 0) {
        const dr0 = Math.max(f32[o], 0), dr1 = Math.max(f32[o + 1], 0);
        const dr2 = Math.min(f32[o] + f32[o + 2], vpW), dr3 = Math.min(f32[o + 1] + f32[o + 3], vpH);
        if (dr2 > dr0 && dr3 > dr1) {
          let cx, cy, hx, hy;
          if (kind === 2 || kind === 7) {
            [cx, cy, hx, hy] = bareTextBox(f32, o);
          } else if (kind === 10) {
            cx = f32[o] + f32[o + 2] * 0.5; cy = f32[o + 1] + f32[o + 3] * 0.5;
            hx = hy = Math.max(-f32[o + 23] * 0.5, 1.0);
          } else {
            cx = f32[o] + f32[o + 2] * 0.5 + f32[o + 6]; cy = f32[o + 1] + f32[o + 3] * 0.5 + f32[o + 7];
            hx = hy = Math.max(-f32[o + 23] * 0.5, 1.0);
          }
          const sr = [
            Math.max(cx - 0.76 * hx - pad, 0), Math.max(cy - 0.60 * hy - pad, 0),
            Math.min(cx + 0.76 * hx + pad, vpW), Math.min(cy + 0.60 * hy + pad, vpH),
          ];
          if (sr[2] > sr[0] && sr[3] > sr[1]) {
            const req0 = Math.min(dr0, sr[0]), req1 = Math.min(dr1, sr[1]);
            const req2 = Math.max(dr2, sr[2]), req3 = Math.max(dr3, sr[3]);
            const occSr = [
              sr[0] - curGlassMargin, sr[1] - curGlassMargin,
              sr[2] + curGlassMargin, sr[3] + curGlassMargin,
            ];
            for (let di = elig.length - 1; di >= 0; di--) {
              const d = elig[di];
              if (d.idx >= curGlassStart) continue;
              if (d.vx0 <= req0 && d.vy0 <= req1 && d.vx1 >= req2 && d.vy1 >= req3) {
                let occluded = false;
                let runJ = d.idx + 1;
                let prevTidJ = 0;
                let hasPrevTid = false;
                for (let j = d.idx + 1; j < curGlassStart; ) {
                  const bo = j * INST;
                  const kj = Math.round(f32[bo + 5]);
                  if (kj === 12) { hasPrevTid = false; j++; continue; }
                  if (kj === 8) {
                    let cn = Math.round(f32[bo + 12]);
                    if (cn < 0) cn = 0;
                    if (j + 1 + cn > count) cn = count - j - 1;
                    if (f32[bo + 32] !== 0) { occluded = true; break; }
                    const lm = Math.max(f32[bo + 7], 0) * 3 + Math.max(f32[bo + 14], 0) + 4;
                    let lx0 = f32[bo], ly0 = f32[bo + 1], lx1 = f32[bo] + f32[bo + 2], ly1 = f32[bo + 1] + f32[bo + 3];
                    for (let ci = j + 1; ci < j + 1 + cn; ci++) {
                      const cbo = ci * INST;
                      const ck = Math.round(f32[cbo + 5]);
                      if (ck === 12 || f32[cbo + 2] <= 0 || f32[cbo + 3] <= 0) continue;
                      if (f32[cbo] < lx0) lx0 = f32[cbo];
                      if (f32[cbo + 1] < ly0) ly0 = f32[cbo + 1];
                      if (f32[cbo] + f32[cbo + 2] > lx1) lx1 = f32[cbo] + f32[cbo + 2];
                      if (f32[cbo + 1] + f32[cbo + 3] > ly1) ly1 = f32[cbo + 1] + f32[cbo + 3];
                    }
                    if (lx1 + lm > occSr[0] && lx0 - lm < occSr[2] && ly1 + lm > occSr[1] && ly0 - lm < occSr[3]) {
                      occluded = true;
                      break;
                    }
                    hasPrevTid = false;
                    j += 1 + cn;
                    continue;
                  }
                  if (kj === 9) {
                    if (reaches(j, j, occSr)) { occluded = true; break; }
                    hasPrevTid = false;
                    j++;
                    continue;
                  }
                  const tidJ = f32[bo + 20];
                  if (tidJ < 0) {
                    if (!hasPrevTid || tidJ !== prevTidJ) {
                      runJ = j;
                      prevTidJ = tidJ;
                      hasPrevTid = true;
                    }
                  } else {
                    runJ = j;
                    hasPrevTid = false;
                  }
                  if (reaches(j, runJ, occSr)) { occluded = true; break; }
                  j++;
                }
                if (!occluded) {
                  donorOfBuf[i] = d.tid;
                  donorDelegatedCount++;
                }
                break;
              }
            }
          }
        }
      }
      i++;
    }
    return donorDelegatedCount;
  }

  function slotFill(m, frameClock) {
    const L = grabBlurred(m);
    let t0 = -1, t1 = -1, t2 = -1, t3 = -1, t4 = -1, fallback = -1;
    for (let i = 0; i < GLASS_SLOTS; i++) {
      // (a donor's slot, the words it serves still to draw this pass: kept)
      if (donorPinnedSlots.has(i) || damagePinnedSlots.has(glassSlots[i])) continue;
      const s = glassSlots[i];
      if (fallback < 0 || s.used < glassSlots[fallback].used) fallback = i;
      if (s.used > frameClock) continue;
      const hasBt = s.bt !== null;
      const sameTex = hasBt && s.bw === L.w && s.bh === L.h && s.bf === L.format;
      if (!s.valid) {
        if (sameTex) { if (t0 < 0) t0 = i; }
        else if (!hasBt) { if (t1 < 0) t1 = i; }
        else { if (t3 < 0) t3 = i; }
      } else if (sameTex) {
        if (t2 < 0 || s.used < glassSlots[t2].used) t2 = i;
      }
      if (t4 < 0 || s.used < glassSlots[t4].used) t4 = i;
    }
    const idx = t0 >= 0 ? t0 : t1 >= 0 ? t1 : t2 >= 0 ? t2 : t3 >= 0 ? t3 : t4 >= 0 ? t4 : fallback;
    const s = glassSlots[idx];
    s.valid = false;
    s.refs = null;
    if (s.bt && s.bw === L.w && s.bh === L.h && s.bf === L.format) {
      const tmpT = s.bt, tmpFb = s.bfb;
      s.bt = L.t; s.bfb = L.fb;
      L.t = tmpT; L.fb = tmpFb;
    } else {
      if (s.bt) { gl.deleteFramebuffer(s.bfb); gl.deleteTexture(s.bt); }
      s.bt = L.t; s.bfb = L.fb; s.bw = L.w; s.bh = L.h; s.bf = L.format;
      const made = levelTex(s.bf, s.bw, s.bh);
      L.t = made.t; L.fb = made.fb;
    }
    return s;
  }

  function slotShow(m, s) {
    s.used = ++glassSlotsClock;
    s.lastFrame = glassFrameSeq + 1;
    showBlur(m, s.bt, s.bw, s.bh);
  }

  // Each slotKeep gets a fresh key object. Its identity names the whole
  // verified capture (key values + grab + ordered instances + child keys).
  // A hit retains that identity. A refill never inherits it, even on the
  // same texture. Store only the tokens, not a chain of old slot buffers.
  const captureKeys = new Map();
  function rememberCapture(start, slot) {
    const tid = f32[start * INST + 20];
    const token = slot && slot.valid ? slot.key : null;
    if (!captureKeys.has(tid)) captureKeys.set(tid, token);
    else if (captureKeys.get(tid) !== token) captureKeys.set(tid, null);
  }
  function slotKeep(s, m, key, start) {
    // (its copy of what is under it made again where a much smaller one is kept: it does not hold on to a frame's worth)
    if (!s.under || s.under.length < underNowN || s.under.length > Math.max(underNowN * 4, INST * 64)) {
      s.under = new Float32Array(Math.max(underNowN, INST));
    }
    const kept = s.under;
    let refs = null;
    let off = 0;
    for (let p = 0; p < underPicked; p++) {
      const b = underIdx[p] * INST;
      const tid = f32[b + 20];
      if (tid < 0) {
        const child = captureKeys.get(tid);
        if (!child || tid === f32[start * INST + 20]) return;
        (refs ??= [])[p] = child;
      }
      for (let j = 0; j < INST; j++) kept[off + j] = f32[b + j];
      off += INST;
    }
    for (let r = 0; r < underRowsN; r += 2) {
      const b0 = underRows[r] * INST, b1 = underRows[r + 1] * INST;
      kept.set(f32.subarray(b0, b1), off);
      off += b1 - b0;
    }
    s.underN = underNowN;
    s.picked = underPicked;
    // (a copy: grabOf fills the same shapes, corners and edge again for the next capture)
    s.grab = {
      ...m,
      shape: m.shape.slice(0, m.n * 4),
      rad: m.rad.slice(0, m.n * 4),
      edge: m.edge ? m.edge.slice() : null,
    };
    const ga = start * INST;
    s.gx = f32[ga];
    s.gy = f32[ga + 1];
    s.gw = f32[ga + 2];
    s.gh = f32[ga + 3];
    s.gkind = f32[ga + 5];
    s.key = key;
    s.refs = refs;
    s.gamutP3 = surfaceGamutP3 ? 1 : 0;
    s.valid = true;
  }

  // what the run [start, end) of glass sees, frosted glass of the same capture further on (glass.pion
  // shares_capture) too; false when none of it shows. Leaves mainState in place when true.
  function capture(start, end, count, pieces, r, g, b, frameClock, donorOf = null) {
    lastCapturedSlotIdx = -1;
    const m = grabOf(start, end, count, donorOf);
    if (!m) { rememberCapture(start, null); return false; }
    const key = [rtW(), rtH(), rtScale(), r, g, b];
    let s = target === cv?.fb ? damageHits.get(start) : null;
    let known = s || underTake(start, count, pieces, m, donorOf);
    if (!s && known) s = slotSame(m, key, start);
    let reblurred = false;
    if (!s) {
      reblurred = true;
      blurGlass(m);
      s = slotFill(m, frameClock);
      const canKeep = !cutOn || (m.px0 >= cut[0] && m.px0 + m.w <= cut[0] + cut[2] && m.pb0 >= cut[1] && m.pb0 + m.h <= cut[1] + cut[3]);
      if (known && !drewMissing && canKeep) {
        slotKeep(s, m, key, start);
        // An unresolved child is not cacheable. Replaying the same frame
        // must not keep resetting the settling deadline.
        if (!s.valid) known = false;
      }
    }
    rememberCapture(start, s);
    lastCapturedSlotIdx = glassSlots.indexOf(s);
    slotShow(m, s);
    // (blurred again only as what is under it could not be kept, in a frame drawn again the same: not changed)
    const backdropChanged = reblurred && (known || !adSameAgain);
    const adPend = adCollectAndMatch(start, count, m, backdropChanged, bdTex, adCurDt, adFrameSerial, reblurred && !backdropChanged, s.valid ? s.key : null);
    const adRan = adPend.length > 0;
    if (adRan) adRunUpdates(adPend, adCurDt);
    const veilRan = veilRunUpdates(start, end, count, backdropChanged, adCurDt, adFrameSerial, donorOf);
    adFillUniforms();
    if (reblurred || adRan || veilRan) {
      mainState();
    } else {
      // Pure LRU hit: target FBO, viewport, scissor, VAO, blend, and other texture units are unchanged.
      gl.activeTexture(gl.TEXTURE2);
      gl.bindTexture(gl.TEXTURE_2D, bdTex || standTex);
      progGen++;
    }
    return true;
  }
  // the main programs' state, after the passes
  function mainState() {
    gl.bindFramebuffer(gl.FRAMEBUFFER, target);
    const bottom = blurBottom();
    gl.viewport(0, 0 - bottom, rtW(), rtH());
    if (cutOn) {
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(cut[0], cut[1] - bottom, cut[2], cut[3]);
    } else {
      gl.disable(gl.SCISSOR_TEST);
    }
    gl.enable(gl.BLEND);
    gl.bindVertexArray(vao);
    gl.activeTexture(gl.TEXTURE6);
    gl.bindTexture(gl.TEXTURE_2D, instTex || standTex);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D_ARRAY, atlasTex);
    gl.activeTexture(gl.TEXTURE2);
    gl.bindTexture(gl.TEXTURE_2D, bdTex || standTex);
    gl.activeTexture(gl.TEXTURE4);
    gl.bindTexture(gl.TEXTURE_2D, adTex[adCur] || standTex);
    gl.activeTexture(gl.TEXTURE5);
    gl.bindTexture(gl.TEXTURE_2D, veil.tex[veil.cur] || standTex);
    progGen++;
    progNow = null;
  }

  // ---- banded scissor strips (src/host/bands.h) ----
  const MB_BAND_COST = 4096, MB_PIECE_COST = 16384, MB_BAND_MARGIN = 2, MB_BAND_ROWS = 8, MB_STRIPS = 140;
  const bandOut = new Int32Array(MB_STRIPS * 5);
  const bandTry = new Int32Array(MB_STRIPS * 5);
  const bandHole = { x0: 0, y0: 0, x1: 0, y1: 0, r0: 0, r1: 0, r2: 0, r3: 0 };
  const bandWhole = { x0: 0, y0: 0, x1: 0, y1: 0 };
  const bandR = new Float32Array(4);
  const bandSpan = [0, 0];
  const bandPiecesX0 = new Int32Array(11), bandPiecesY0 = new Int32Array(11);
  const bandPiecesX1 = new Int32Array(11), bandPiecesY1 = new Int32Array(11);

  function mbRoundSpan(s, y, t, outIdx) {
    const x0 = s.x0 + t, y0 = s.y0 + t, x1 = s.x1 - t, y1 = s.y1 - t;
    if (y < y0 || y > y1 || x1 <= x0) return false;
    const top = y < (s.y0 + s.y1) * 0.5;
    const left = top ? s.r0 : s.r3, right = top ? s.r1 : s.r2;
    const dy = top ? y - y0 : y1 - y;
    let inL = 0, inR = 0;
    const rhoL = left - t;
    if (rhoL > 0 && dy < rhoL) {
      const d = rhoL - dy;
      inL = rhoL - Math.sqrt(Math.max(rhoL * rhoL - d * d, 0));
    }
    const rhoR = right - t;
    if (rhoR > 0 && dy < rhoR) {
      const d = rhoR - dy;
      inR = rhoR - Math.sqrt(Math.max(rhoR * rhoR - d * d, 0));
    }
    const l = x0 + inL, r = x1 - inR;
    bandSpan[outIdx] = l;
    bandSpan[outIdx + 1] = r;
    return l < r;
  }

  function mbRoundNarrowest(s, y0, y1, t) {
    const a = mbRoundSpan(s, y0, t, 0);
    const l0 = bandSpan[0], r0 = bandSpan[1];
    const b = mbRoundSpan(s, y1, t, 0);
    const l1 = bandSpan[0], r1 = bandSpan[1];
    const l = Math.max(l0, l1), r = Math.min(r0, r1);
    bandSpan[0] = l;
    bandSpan[1] = r;
    return a && b && l < r;
  }

  function mbInside(a, up, inset, scale, o) {
    const hw = f32[a + 2] * 0.5, hh = f32[a + 3] * 0.5;
    const room = Math.min(hw, hh);
    if (room <= inset) return false;
    for (let i = 0; i < 4; i++) {
      const raw = f32[a + 36 + i];
      if (raw < 0) { bandR[i] = Math.min(-raw, room) * scale; continue; }
      const rr = Math.min(raw, room);
      if (rr <= 0) { bandR[i] = 0; continue; }
      if (room - rr < 0.25 * rr) return false;
      bandR[i] = Math.min(rr * 1.25, room) * scale;
    }
    const t = inset * scale;
    o.x0 = f32[a] * scale + t;
    o.y0 = (f32[a + 1] - up) * scale + t;
    o.x1 = (f32[a] + f32[a + 2]) * scale - t;
    o.y1 = (f32[a + 1] - up + f32[a + 3]) * scale - t;
    o.r0 = Math.max(bandR[0] - t, 0);
    o.r1 = Math.max(bandR[1] - t, 0);
    o.r2 = Math.max(bandR[2] - t, 0);
    o.r3 = Math.max(bandR[3] - t, 0);
    return o.x0 < o.x1 && o.y0 < o.y1;
  }

  function mbCutAlike(a, b) {
    for (let k = 16; k < INST; k++) {
      if ((k >= 20 && k < 24) || (k >= 36 && k < 40)) continue;
      if (f32[a + k] !== f32[b + k]) return false;
    }
    return true;
  }

  function mbWhole(a, kind, scale, toX0, toY0, toX1, toY1) {
    const grow = kind === 2 ? f32[a + 7] * 3 + 2 : 1;
    let x0 = Math.floor((f32[a] - grow) * scale);
    let y0 = Math.floor((f32[a + 1] - grow) * scale);
    let x1 = Math.ceil((f32[a] + f32[a + 2] + grow) * scale);
    let y1 = Math.ceil((f32[a + 1] + f32[a + 3] + grow) * scale);
    if (f32[a + 35] < 0.5) {
      x0 = Math.max(x0, Math.floor(Math.max(f32[a + 16] * scale, -1e8)));
      y0 = Math.max(y0, Math.floor(Math.max(f32[a + 17] * scale, -1e8)));
      x1 = Math.min(x1, Math.ceil(Math.min(f32[a + 18] * scale, 1e8)));
      y1 = Math.min(y1, Math.ceil(Math.min(f32[a + 19] * scale, 1e8)));
      // (the rect of its rounded shape, a pixel round it for its covered edge: bands.h mb_whole)
      if (f32[a + 24] > 0 || f32[a + 25] > 0 || f32[a + 26] > 0 || f32[a + 27] > 0) {
        x0 = Math.max(x0, Math.floor(Math.max(f32[a + 60] * scale, -1e8)) - 1);
        y0 = Math.max(y0, Math.floor(Math.max(f32[a + 61] * scale, -1e8)) - 1);
        x1 = Math.min(x1, Math.ceil(Math.min(f32[a + 62] * scale, 1e8)) + 1);
        y1 = Math.min(y1, Math.ceil(Math.min(f32[a + 63] * scale, 1e8)) + 1);
      }
    }
    bandWhole.x0 = Math.max(x0, toX0);
    bandWhole.y0 = Math.max(y0, toY0);
    bandWhole.x1 = Math.min(x1, toX1);
    bandWhole.y1 = Math.min(y1, toY1);
  }

  function mbPieces(a, scale, toX0, toY0, toX1, toY1, out, minFlat) {
    for (let k = 0; k < 4; k++) if (f32[a + 24 + k] > 0 || f32[a + 44 + k] !== 0) return -1;
    if (f32[a + 53] !== 0 || f32[a + 55] !== 0 || f32[a + 57] !== 0 || f32[a + 59] !== 0 || f32[a + 35] > 0.5) return -1;
    mbWhole(a, 0, scale, toX0, toY0, toX1, toY1);
    const hw = f32[a + 2] * 0.5, hh = f32[a + 3] * 0.5, room = Math.min(hw, hh);
    for (let i = 0; i < 4; i++) {
      const raw = f32[a + 36 + i];
      if (raw < 0) { bandR[i] = Math.min(-raw, room) * scale; continue; }
      const rr = Math.min(raw, room);
      if (rr <= 0) { bandR[i] = 0; continue; }
      if (room - rr < 0.25 * rr) return -1;
      bandR[i] = Math.min(rr * 1.25, room) * scale;
    }
    const m = MB_BAND_MARGIN;
    const x0 = f32[a] * scale, y0 = f32[a + 1] * scale, x1 = (f32[a] + f32[a + 2]) * scale, y1 = (f32[a + 1] + f32[a + 3]) * scale;
    const inX0 = Math.max(Math.ceil(f32[a + 16] * scale) + 1, toX0);
    const inY0 = Math.max(Math.ceil(f32[a + 17] * scale) + 1, toY0);
    const inX1 = Math.min(Math.floor(f32[a + 18] * scale) - 1, toX1);
    const inY1 = Math.min(Math.floor(f32[a + 19] * scale) - 1, toY1);
    const c0 = bandWhole.x0, c5 = bandWhole.x1, r0 = bandWhole.y0, r5 = bandWhole.y1;
    let c1 = Math.ceil(x0 + m), c4 = Math.floor(x1 - m), r1 = Math.ceil(y0 + m), r4 = Math.floor(y1 - m);
    if (c1 < inX0) c1 = inX0;
    if (c4 > inX1) c4 = inX1;
    if (r1 < inY0) r1 = inY0;
    if (r4 > inY1) r4 = inY1;
    if (c1 < c0 || r1 < r0 || c4 > c5 || r4 > r5 || c1 >= c4 || r1 >= r4) return -1;
    let c2 = Math.ceil(x0 + Math.max(bandR[0], bandR[3])), c3 = Math.floor(x1 - Math.max(bandR[1], bandR[2]));
    let r2 = Math.ceil(y0 + Math.max(bandR[0], bandR[1])), r3 = Math.floor(y1 - Math.max(bandR[3], bandR[2]));
    if (c2 < c1) c2 = c1;
    if (c3 > c4) c3 = c4;
    if (r2 < r1) r2 = r1;
    if (r3 > r4) r3 = r4;
    if (c2 > c3) { const mid = ((c2 + c3) / 2) | 0; c2 = c3 = mid < c1 ? c1 : mid > c4 ? c4 : mid; }
    if (r2 > r3) { const mid = ((r2 + r3) / 2) | 0; r2 = r3 = mid < r1 ? r1 : mid > r4 ? r4 : mid; }
    bandPiecesX0[0] = c2; bandPiecesY0[0] = r1; bandPiecesX1[0] = c3; bandPiecesY1[0] = r2;
    bandPiecesX0[1] = c1; bandPiecesY0[1] = r2; bandPiecesX1[1] = c4; bandPiecesY1[1] = r3;
    bandPiecesX0[2] = c2; bandPiecesY0[2] = r3; bandPiecesX1[2] = c3; bandPiecesY1[2] = r4;
    bandPiecesX0[3] = c0; bandPiecesY0[3] = r0; bandPiecesX1[3] = c5; bandPiecesY1[3] = r1;
    bandPiecesX0[4] = c0; bandPiecesY0[4] = r1; bandPiecesX1[4] = c2; bandPiecesY1[4] = r2;
    bandPiecesX0[5] = c3; bandPiecesY0[5] = r1; bandPiecesX1[5] = c5; bandPiecesY1[5] = r2;
    bandPiecesX0[6] = c0; bandPiecesY0[6] = r2; bandPiecesX1[6] = c1; bandPiecesY1[6] = r3;
    bandPiecesX0[7] = c4; bandPiecesY0[7] = r2; bandPiecesX1[7] = c5; bandPiecesY1[7] = r3;
    bandPiecesX0[8] = c0; bandPiecesY0[8] = r3; bandPiecesX1[8] = c2; bandPiecesY1[8] = r4;
    bandPiecesX0[9] = c3; bandPiecesY0[9] = r3; bandPiecesX1[9] = c5; bandPiecesY1[9] = r4;
    bandPiecesX0[10] = c0; bandPiecesY0[10] = r4; bandPiecesX1[10] = c5; bandPiecesY1[10] = r5;
    let flat = 0, n = 0;
    for (let k = 0; k < 11; k++) {
      const px0 = bandPiecesX0[k], py0 = bandPiecesY0[k], px1 = bandPiecesX1[k], py1 = bandPiecesY1[k];
      if (px1 <= px0 || py1 <= py0) continue;
      const o = n * 5;
      out[o] = px0; out[o + 1] = py0; out[o + 2] = px1; out[o + 3] = py1; out[o + 4] = k < 3 ? 1 : 0;
      if (k < 3) flat += (px1 - px0) * (py1 - py0);
      n++;
    }
    if (flat < minFlat || flat < n * MB_PIECE_COST) return -1;
    return n;
  }

  function mbBandKind(i) {
    const kind = Math.round(f32[i * INST + 5]);
    return kind === 0 || kind === 2;
  }

  let stripsOn = true, fastRectOn = true;

  function mbBands(i, count, scale, toX0, toY0, toX1, toY1, out, minFlat) {
    if (!stripsOn) return -1;
    const a = i * INST;
    const kind = Math.round(f32[a + 5]);
    // (slot 23 below 0: a bubble's tail (kind 0, 5) or adaptive ink of bare words (kind 0, 7): the fragment shader's
    // own shape and ink, never the flat colour's or a box's bands)
    if (f32[a + 32] !== 0 || f32[a + 20] !== 0 || f32[a + 23] < 0) return -1;
    if (kind === 2) {
      // (inside its box alone, an inset shadow: drawn whole)
      if (f32[a + 12] < -0.5) return -1;
      if (f32[a + 12] > 0.5) {
        if (!mbInside(a, f32[a + 13], 0, scale, bandHole)) return -1;
      } else {
        if (i + 1 >= count) return -1;
        const b = a + INST;
        if (Math.round(f32[b + 5]) !== 0 || f32[b + 20] !== 0 || f32[b + 11] !== 1 || f32[b + 22] > 0) return -1;
        if (f32[b + 6] > 0 && f32[b + 15] !== 1) return -1;
        if (!mbCutAlike(a, b)) return -1;
        for (let k = 0; k < 4; k++) if (f32[b + 24 + k] > 0 || f32[b + 44 + k] > 0) return -1;
        if (f32[b + 53] !== 0 || f32[b + 55] !== 0 || f32[b + 57] !== 0 || f32[b + 59] !== 0) return -1;
        if (!mbInside(b, 0, 0, scale, bandHole)) return -1;
      }
    } else if (kind === 0) {
      if (f32[a + 22] > 0) return -1;
      if (f32[a + 11] > 0 && f32[a + 6] <= 0) {
        if (Math.abs(f32[a + 2]) * Math.abs(f32[a + 3]) * scale * scale < MB_PIECE_COST) return -1;
        return mbPieces(a, scale, toX0, toY0, toX1, toY1, out, minFlat);
      }
      if (f32[a + 11] !== 0 || f32[a + 6] <= 0) return -1;
      if (!mbInside(a, 0, f32[a + 6], scale, bandHole)) return -1;
    } else {
      return -1;
    }
    mbWhole(a, kind, scale, toX0, toY0, toX1, toY1);
    const wx0 = bandWhole.x0, wy0 = bandWhole.y0, wx1 = bandWhole.x1, wy1 = bandWhole.y1;
    const wholeArea = wx1 > wx0 && wy1 > wy0 ? (wx1 - wx0) * (wy1 - wy0) : 0;
    if (wholeArea <= MB_BAND_COST) return -1;
    const m = MB_BAND_MARGIN;
    const top = wy0, bottom = wy1;
    let hTop = Math.ceil(bandHole.y0 + m), hBottom = Math.floor(bandHole.y1 - m);
    const rTop = Math.max(bandHole.r0, bandHole.r1), rBottom = Math.max(bandHole.r2, bandHole.r3);
    const hrx0 = Math.max(wx0, Math.ceil(bandHole.x0 + m)), hry0 = Math.max(wy0, hTop);
    const hrx1 = Math.min(wx1, Math.floor(bandHole.x1 - m)), hry1 = Math.min(wy1, hBottom);
    const hrArea = hrx1 > hrx0 && hry1 > hry0 ? (hrx1 - hrx0) * (hry1 - hry0) : 0;
    if (hrArea <= 2 * MB_BAND_COST) return -1;
    let mTop = hTop + Math.ceil(rTop), mBottom = hBottom - Math.ceil(rBottom);
    if (mTop > mBottom) mTop = mBottom = ((mTop + mBottom) / 2) | 0;
    const clampY = (y) => (y < top ? top : y > bottom ? bottom : y);
    hTop = clampY(hTop); hBottom = clampY(hBottom); mTop = clampY(mTop); mBottom = clampY(mBottom);
    let best = wholeArea + MB_BAND_COST, last = -1, found = -1;
    const rows = Math.max(mTop - hTop, hBottom - mBottom);
    for (let k = 1; k <= 32 && (k === 1 || ((rows / k) | 0) >= MB_BAND_ROWS); k *= 2) {
      let n = 0, cost = 0;
      for (let s = 0; s < 2 * k + 3; s++) {
        let y0, y1;
        if (hTop >= hBottom) {
          if (s > 0) break;
          y0 = top; y1 = bottom;
        } else if (s === 0) {
          y0 = top; y1 = hTop;
        } else if (s <= k) {
          y0 = hTop + (((mTop - hTop) * (s - 1)) / k | 0);
          y1 = hTop + (((mTop - hTop) * s) / k | 0);
        } else if (s === k + 1) {
          y0 = mTop; y1 = mBottom;
        } else if (s <= 2 * k + 1) {
          const j = s - k - 2;
          y0 = mBottom + (((hBottom - mBottom) * j) / k | 0);
          y1 = mBottom + (((hBottom - mBottom) * (j + 1)) / k | 0);
        } else {
          y0 = hBottom; y1 = bottom;
        }
        if (y0 >= y1) continue;
        let hl = 0, hrr = 0;
        if (y0 >= hTop && y1 <= hBottom && mbRoundNarrowest(bandHole, y0, y1, m)) {
          hl = Math.max(wx0, Math.ceil(bandSpan[0]));
          hrr = Math.min(wx1, Math.floor(bandSpan[1]));
        }
        if (hl >= hrr) {
          if (wx1 > wx0) {
            const o = n * 5;
            bandTry[o] = wx0; bandTry[o + 1] = y0; bandTry[o + 2] = wx1; bandTry[o + 3] = y1; bandTry[o + 4] = 0;
            n++;
            cost += (wx1 - wx0) * (y1 - y0) + MB_BAND_COST;
          }
        } else {
          if (hl > wx0) {
            const o = n * 5;
            bandTry[o] = wx0; bandTry[o + 1] = y0; bandTry[o + 2] = hl; bandTry[o + 3] = y1; bandTry[o + 4] = 0;
            n++;
            cost += (hl - wx0) * (y1 - y0) + MB_BAND_COST;
          }
          if (wx1 > hrr) {
            const o = n * 5;
            bandTry[o] = hrr; bandTry[o + 1] = y0; bandTry[o + 2] = wx1; bandTry[o + 3] = y1; bandTry[o + 4] = 0;
            n++;
            cost += (wx1 - hrr) * (y1 - y0) + MB_BAND_COST;
          }
        }
      }
      if (cost < best) {
        best = cost;
        found = n;
        out.set(bandTry.subarray(0, n * 5), 0);
      }
      if (last >= 0 && cost >= last) break;
      last = cost;
    }
    return found;
  }

  // Instances first to first + count of what frameUpload wrote drawn.
  function drawRun(first, count) {
    setBaseInst(first);
    gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, count);
  }

  function isSimpleRect(i) {
    if (!fastRectOn) return false;
    const b = i * INST;
    return Math.round(f32[b + 5]) === 0 && f32[b + 6] <= 0 &&
      f32[b + 20] === 0 && f32[b + 21] === 0 && f32[b + 22] === 0 && f32[b + 23] === 0 &&
      f32[b + 24] <= 0 && f32[b + 25] <= 0 && f32[b + 26] <= 0 && f32[b + 27] <= 0 &&
      f32[b + 32] === 0 && f32[b + 4] >= 0 &&
      f32[b + 36] === 0 && f32[b + 37] === 0 && f32[b + 38] === 0 && f32[b + 39] === 0 &&
      f32[b + 44] === 0 && f32[b + 45] === 0 && f32[b + 46] === 0 && f32[b + 47] === 0 &&
      f32[b + 53] === 0 && f32[b + 55] === 0 && f32[b + 57] === 0 && f32[b + 59] === 0;
  }

  function isRedundantClearRect(i, cw, ch, cr, cg, cb) {
    if (!(cw > 0 && ch > 0)) return false;
    const b = i * INST;
    return Math.round(f32[b + 5]) === 0 && f32[b + 2] > 0 && f32[b + 3] > 0 && f32[b + 4] === 0 && f32[b + 6] <= 0 &&
      f32[b + 20] === 0 && f32[b + 21] === 0 && f32[b + 22] === 0 && f32[b + 23] === 0 &&
      f32[b + 24] <= 0 && f32[b + 25] <= 0 && f32[b + 26] <= 0 && f32[b + 27] <= 0 &&
      f32[b + 32] === 0 &&
      f32[b + 36] === 0 && f32[b + 37] === 0 && f32[b + 38] === 0 && f32[b + 39] === 0 &&
      f32[b + 44] === 0 && f32[b + 45] === 0 && f32[b + 46] === 0 && f32[b + 47] === 0 &&
      f32[b + 53] === 0 && f32[b + 55] === 0 && f32[b + 57] === 0 && f32[b + 59] === 0 &&
      f32[b] <= 0 && f32[b + 1] <= 0 && f32[b] + f32[b + 2] >= cw && f32[b + 1] + f32[b + 3] >= ch &&
      f32[b + 16] <= 0 && f32[b + 17] <= 0 && f32[b + 18] >= cw && f32[b + 19] >= ch &&
      Math.abs(f32[b + 11] - 1) <= 1e-6 &&
      Math.abs(f32[b + 8] - cr) <= 1e-6 && Math.abs(f32[b + 9] - cg) <= 1e-6 && Math.abs(f32[b + 10] - cb) <= 1e-6;
  }

  function drawBanded(start, end, count) {
    const W = rtW(), Hh = rtH(), sc = rtScale();
    const bottom = blurBottom();
    const toX0 = cutOn ? cut[0] : 0;
    const toY0 = cutOn ? Hh - (cut[1] + cut[3]) : 0;
    const toX1 = cutOn ? cut[0] + cut[2] : W;
    const toY1 = cutOn ? Hh - cut[1] : Hh;
    // On hardware the extra scissors and draws only pay for large rounded fills.
    // Count flat device pixels after clipping, keeping small damage in one batch.
    const minFlat = (coldDraws && winActive === 0) || H.env('INVAR_STRIPS') === 'pieces' ? 0 : 1024 * 1024;
    let s = start;
    for (let i = start; i < end; i++) {
      if (!mbBandKind(i)) continue;
      if (minFlat) {
        const a = i * INST;
        if (Math.round(f32[a + 5]) === 0 && f32[a + 11] > 0 && f32[a + 6] <= 0 &&
            (f32[a + 2] * f32[a + 3] * sc * sc < minFlat ||
             (f32[a + 36] === 0 && f32[a + 37] === 0 && f32[a + 38] === 0 && f32[a + 39] === 0) ||
             f32[a + 22] !== 0 || f32[a + 23] !== 0)) continue;
      }
      const n = mbBands(i, count, sc, toX0, toY0, toX1, toY1, bandOut, minFlat);
      if (n < 0) continue;
      if (i > s) drawRun(s, i - s);
      gl.enable(gl.SCISSOR_TEST);
      let prevFlat = false;
      const vpW = W / sc, vpH = Hh / sc;
      for (let k = 0; k < n; k++) {
        const o = k * 5;
        // (a band's inside in the flat colour's program, linked as it is first drawn with)
        const flat = !!(bandOut[o + 4] && ensureProgFlat());
        if (k === 0 || flat !== prevFlat) {
          useGl(flat ? progFlat : progNow);
          if (flat && (ufVpW !== vpW || ufVpH !== vpH)) {
            gl.uniform2f(ufVp, vpW, vpH);
            ufVpW = vpW; ufVpH = vpH;
          }
          prevFlat = flat;
        }
        gl.scissor(bandOut[o], Hh - bandOut[o + 3] - bottom, bandOut[o + 2] - bandOut[o], bandOut[o + 3] - bandOut[o + 1]);
        drawRun(i, 1);
      }
      if (prevFlat) useGl(progNow);
      if (cutOn) gl.scissor(cut[0], cut[1] - bottom, cut[2], cut[3]);
      else gl.disable(gl.SCISSOR_TEST);
      s = i + 1;
    }
    if (end > s) drawRun(s, end - s);
  }

  // ---- offscreen physical-pixel tile layers (MB_LAYER_TEX + id) ----
  const LAYER_TEX = 12582912;
  // (layer ids of pictures of a window's frame shown, ui's capture_frame_snapshot: the only layers drawn with the
  // window's adaptive glass and bare words' state, read only, where they are its size and scale)
  const FRAME_SNAP_ID_MIN = 1048576, FRAME_SNAP_ID_MAX = 1572863;
  const layers = new Map();
  let layerF32 = new Float32Array(INST * 256);
  const customShaders = new Map();
  let shaderVao = null;
  let shaderF16Ok = null;
  const shaderUBuf = new Float32Array(64);
  const shaderFlipBuf = new Float32Array(4);

  function texSourceOf(tid) {
    return tid > LAYER_TEX
      ? layers.get(tid - LAYER_TEX)
      : tid > VIEW_TEX ? views.get(tid - VIEW_TEX)
      : tid > STREAM_TEX
        ? streams.get(tid - STREAM_TEX)
        : tid
          ? images.get(tid)
          : null;
  }

  function flipLayerUVs(arr, count) {
    for (let i = 0; i < count; i++) {
      const b = i * INST;
      const k = Math.round(arr[b + 5]);
      if ((arr[b + 20] | 0) > LAYER_TEX && (k === 4 || k === 17)) {
        arr[b + 13] = 1 - arr[b + 13];
        arr[b + 15] = -arr[b + 15];
      }
    }
  }

  H.layerSupported = () => (activeBackendKind === 'webgpu' ? (isWgpuActive() ? 1 : 0) : (mainGl() ? 1 : 0));
  H.layerRender = (id, physW, physH, scale, f64, count) => {
    if (expandGroups(f64, count)) { f64 = expanded; count = written; }
    const callerAngle = glassLightAngle;
    return inWin(0, () => {
      const prevAngle = glassLightAngle;
      const angleChanged = callerAngle !== prevAngle;
      if (angleChanged) {
        glassLightAngle = callerAngle;
        if (!isWgpuActive()) progGen++;
      }
      try {
        if (isWgpuActive()) return wgpuLayerRender(id, physW, physH, scale, f64, count);
        if (!gl || id <= 0 || physW <= 0 || physH <= 0 || !(scale > 0) || count < 0) return 0;
        let L = layers.get(id);
        if (!L || L.w !== physW || L.h !== physH || L.isF16 || L.mipmaps) {
          if (L) {
            if (L.fb) gl.deleteFramebuffer(L.fb);
            if (L.tex) gl.deleteTexture(L.tex);
          }
          const tex = gl.createTexture();
          gl.bindTexture(gl.TEXTURE_2D, tex);
          gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, physW, physH);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
          const fb = gl.createFramebuffer();
          gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
          gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
          // (a layer the context could not make: none kept under its id, the caller told it failed)
          if (!tex || !fb || gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
            if (fb) gl.deleteFramebuffer(fb);
            if (tex) gl.deleteTexture(tex);
            layers.delete(id);
            gl.bindFramebuffer(gl.FRAMEBUFFER, null);
            return 0;
          }
          L = { tex, fb, w: physW, h: physH, isF16: false };
          layers.set(id, L);
        }
        const len = count * INST;
        if (layerF32.length < len + INST) layerF32 = new Float32Array(len * 2 + INST);
        if (len > 0) {
          if (typeof f64.subarray === 'function') layerF32.set(f64.subarray(0, len), 0);
          else for (let i = 0; i < len; i++) layerF32[i] = f64[i];
          flipLayerUVs(layerF32, count);
        }
        layerF32.fill(0, len, len + INST);
        f32Gen++;

        const savedF32 = f32;
        const savedTarget = target;
        const savedCurW = curW, savedCurH = curH, savedCurScale = curScale;
        const savedCutOn = cutOn;
        const savedCut0 = cut[0], savedCut1 = cut[1], savedCut2 = cut[2], savedCut3 = cut[3];
        const savedDrewMissing = drewMissing;
        const savedAdMode = adMode;
        try {
          f32 = layerF32;
          target = L.fb;
          // (a picture of the window's frame shown, at its size and scale: its adaptive glass and bare words as the
          // window's state has them now, read only; any other layer stateless, a subtree's of the same size too)
          const wholeWindow = savedAdMode >= 0 && id >= FRAME_SNAP_ID_MIN && id <= FRAME_SNAP_ID_MAX &&
            Math.abs(scale - savedCurScale) < 1e-3 &&
            physW === savedCurW && physH === savedCurH;
          adMode = wholeWindow ? 0 : -1;
          if (wholeWindow) veilAssign(count, adFrameSerial);
          uploadedFor = -1;
          frameUpload(count);
          drawFrame(count, 0, 0, 0, false, 0, physW, physH, scale, false);
        } finally {
          if (coldDraws?.turn?.pend.done && !coldDraws.fence) endColdTurn(coldDraws);
          f32 = savedF32;
          startNeededGen = -1;
          startNeededScale = 0;
          target = savedTarget;
          adMode = savedAdMode;
          uploadedFor = -1;
          curW = savedCurW;
          curH = savedCurH;
          curScale = savedCurScale;
          cutOn = savedCutOn;
          cut[0] = savedCut0; cut[1] = savedCut1; cut[2] = savedCut2; cut[3] = savedCut3;
          drewMissing = savedDrewMissing;
          progGen++;
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        }
        L.gamutP3 = surfaceGamutP3 ? 1 : 0;
        slotsForget(LAYER_TEX + id);
        slotsInvalidateLayer(LAYER_TEX + id);
        cvOk = false;
        return 1;
      } finally {
        if (angleChanged) {
          glassLightAngle = prevAngle;
          if (!isWgpuActive()) progGen++;
        }
      }
    }) || 0;
  };
  H.layerDestroy = (id) => {
    inWin(0, () => {
      const L = layers.get(id);
      if (!L) return;
      layers.delete(id);
      if (L.wgpuTex) {
        destroyWgpuTex(L.wgpuTex);
      }
      if (gl) {
        if (L.fb) gl.deleteFramebuffer(L.fb);
        if (L.tex) gl.deleteTexture(L.tex);
      }
      slotsForget(LAYER_TEX + id);
      slotsInvalidateLayer(LAYER_TEX + id);
      cvOk = false;
      invalidateWgpuSurfaces(true);
    });
  };
  H.layerReadRgba = (id, dst) => inWin(0, () => {
    if (activeBackendKind === 'webgpu') return 0;
    if (!gl || (id | 0) <= 0 || !dst || !dst.byteLength) return 0;
    const L = layers.get(id | 0);
    if (!L || !L.fb || L.w <= 0 || L.h <= 0) return 0;
    const w = L.w | 0, h = L.h | 0;
    const rowBytes = w * 4;
    const need = rowBytes * h;
    if (need <= 0 || dst.byteLength < need) return 0;
    const prevReadFb = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING);
    const prevAlign = gl.getParameter(gl.PACK_ALIGNMENT);
    try {
      glDrainError(gl);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, L.fb);
      if (gl.getError() !== gl.NO_ERROR) return 0;
      gl.pixelStorei(gl.PACK_ALIGNMENT, 1);
      if (L.isF16) {
        const tmp = new Float32Array(need);
        gl.readPixels(0, 0, w, h, gl.RGBA, gl.FLOAT, tmp);
        if (gl.getError() !== gl.NO_ERROR) return 0;
        for (let y = 0; y < h; y++) {
          const srcOff = (h - 1 - y) * rowBytes;
          const dstOff = y * rowBytes;
          for (let i = 0; i < rowBytes; i++) {
            const v = tmp[srcOff + i];
            dst[dstOff + i] = !(v > 0) ? 0 : (v >= 1 ? 255 : Math.round(v * 255));
          }
        }
      } else {
        const tmp = new Uint8Array(need);
        gl.readPixels(0, 0, w, h, gl.RGBA, gl.UNSIGNED_BYTE, tmp);
        if (gl.getError() !== gl.NO_ERROR) return 0;
        for (let y = 0; y < h; y++) {
          const srcOff = (h - 1 - y) * rowBytes;
          dst.set(tmp.subarray(srcOff, srcOff + rowBytes), y * rowBytes);
        }
      }
      return need;
    } finally {
      gl.pixelStorei(gl.PACK_ALIGNMENT, prevAlign || 4);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, prevReadFb);
    }
  }) || 0;
  // Top-down, tightly packed, premultiplied-alpha RGBA8 pixels (as layers are sampled and H.layerReadRgba returns
  // them) put into layer `id`, made or remade as an RGBA8 texture of that size; a float16 layer is refused, and an
  // 8-bit layer of the same size with a mip chain keeps it, made again. WebGL2 keeps row 0 at the bottom (as a layer
  // drawn into its framebuffer has it), so the rows go in bottom-up; H.layerReadRgba flips them back.
  H.layerUploadRgba = (id, physW, physH, src) => inWin(0, () => {
    if (activeBackendKind === 'webgpu') {
      return (wgpuState && wgpuState.backend && wgpuState.backend.layerUploadRgba &&
        wgpuState.backend.layerUploadRgba(id | 0, physW | 0, physH | 0, src)) ? 1 : 0;
    }
    const w = physW | 0, h = physH | 0;
    if (!gl || (id | 0) <= 0 || w <= 0 || h <= 0 || w > 16384 || h > 16384 || !src) return 0;
    const rowBytes = w * 4;
    const need = rowBytes * h;
    if (src.byteLength < need) return 0;
    let L = layers.get(id | 0);
    if (L && L.isF16) return 0;
    const same = !!(L && L.tex && L.fb && L.w === w && L.h === h);
    if (!same) {
      const maxDim = gl.getParameter(gl.MAX_TEXTURE_SIZE) | 0;
      if (maxDim <= 0 || w > maxDim || h > maxDim) return 0;
    }
    const flipped = new Uint8Array(need);
    for (let y = 0; y < h; y++) {
      const srcOff = (h - 1 - y) * rowBytes;
      flipped.set(src.subarray(srcOff, srcOff + rowBytes), y * rowBytes);
    }
    const prevActive = gl.getParameter(gl.ACTIVE_TEXTURE);
    const prevDrawFb = gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING);
    const prevUnpackBuf = gl.getParameter(gl.PIXEL_UNPACK_BUFFER_BINDING);
    const prevAlign = gl.getParameter(gl.UNPACK_ALIGNMENT);
    const prevFlip = gl.getParameter(gl.UNPACK_FLIP_Y_WEBGL);
    const prevPremul = gl.getParameter(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL);
    const prevRowLen = gl.getParameter(gl.UNPACK_ROW_LENGTH);
    const prevSkipRows = gl.getParameter(gl.UNPACK_SKIP_ROWS);
    const prevSkipPx = gl.getParameter(gl.UNPACK_SKIP_PIXELS);
    gl.activeTexture(gl.TEXTURE0);
    const prevTex = gl.getParameter(gl.TEXTURE_BINDING_2D);
    let ok = true, tex = null, fb = null;
    try {
      // (errors are read only where a layer's storage is made, as elsewhere: a same-size upload, which may come
      // every frame, reads none, never a synchronous round trip to the GPU process)
      if (!same) while (gl.getError() !== gl.NO_ERROR) {}
      gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, null);
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      gl.pixelStorei(gl.UNPACK_SKIP_ROWS, 0);
      gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, 0);
      if (same) {
        gl.bindTexture(gl.TEXTURE_2D, L.tex);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, w, h, gl.RGBA, gl.UNSIGNED_BYTE, flipped);
        if (L.mipmaps) gl.generateMipmap(gl.TEXTURE_2D);
      } else {
        // (the new texture + framebuffer are made, filled and checked before the layer's entry changes: a refused
        // one leaves the layer as it was)
        tex = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, tex);
        gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, w, h);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, w, h, gl.RGBA, gl.UNSIGNED_BYTE, flipped);
        fb = gl.createFramebuffer();
        gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fb);
        gl.framebufferTexture2D(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
        ok = !!tex && !!fb && gl.checkFramebufferStatus(gl.DRAW_FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE;
      }
      if (!same && gl.getError() !== gl.NO_ERROR) {
        ok = false;
        while (gl.getError() !== gl.NO_ERROR) {}
      }
    } catch {
      ok = false;
    } finally {
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, prevAlign || 4);
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, !!prevFlip);
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, !!prevPremul);
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, prevRowLen | 0);
      gl.pixelStorei(gl.UNPACK_SKIP_ROWS, prevSkipRows | 0);
      gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, prevSkipPx | 0);
      gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, prevUnpackBuf);
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, prevDrawFb);
    }
    let rebind = prevTex;
    if (!same) {
      if (!ok) {
        if (fb) gl.deleteFramebuffer(fb);
        if (tex) gl.deleteTexture(tex);
      } else {
        if (L) {
          if (rebind === L.tex) rebind = null;
          if (L.fb) gl.deleteFramebuffer(L.fb);
          if (L.tex) gl.deleteTexture(L.tex);
        }
        L = { tex, fb, w, h, isF16: false, f16Oom: false };
        layers.set(id | 0, L);
      }
    }
    gl.bindTexture(gl.TEXTURE_2D, rebind);
    gl.activeTexture(prevActive);
    if (!ok) return 0;
    L.gamutP3 = surfaceGamutP3 ? 1 : 0;
    slotsForget(LAYER_TEX + (id | 0));
    slotsInvalidateLayer(LAYER_TEX + (id | 0));
    cvOk = false;
    return 1;
  }) || 0;
  const layerReadReqs = new Map();
  let nextLayerReadReq = 1;
  function clearLayerReadReqs(notify, defer = false) {
    if (!layerReadReqs.size) return;
    const entries = [...layerReadReqs.entries()];
    layerReadReqs.clear();
    const toNotify = [];
    for (const [reqId, entry] of entries) {
      if (entry.cancelled) continue;
      entry.cancelled = true;
      entry.data = null;
      if (notify && !entry.notified) {
        entry.notified = true;
        toNotify.push(reqId);
      }
    }
    if (!toNotify.length || stopped || !outside) return;
    const fire = () => {
      for (let i = 0; i < toNotify.length; i++) {
        if (stopped || !outside) break;
        outside(OUTSIDE_LAYER_READ, toNotify[i], -1);
      }
      if (!stopped) H.requestFrame();
    };
    if (defer) queueMicrotask(fire);
    else fire();
  }
  H.layerReadStart = (layerId) => {
    const lid = layerId | 0;
    if (lid <= 0 || stopped) return 0;
    const L = layers.get(lid);
    if (!L || !(L.w > 0 && L.h > 0)) return 0;
    const w = L.w | 0, h = L.h | 0;
    const reqId = nextLayerReadReq++;
    if (isWgpuActive()) {
      if (!L.wgpuTex) return 0;
      const entry = { layerId: lid, layerGen: L.layerGen, deviceGen, cancelled: false, notified: false, data: null, w, h };
      layerReadReqs.set(reqId, entry);
      wgpuLayerReadRgbaAsync(lid).then((res) => {
        if (entry.cancelled || entry.notified || stopped || layerReadReqs.get(reqId) !== entry) return;
        if (entry.deviceGen !== deviceGen || !res || !res.px) {
          layerReadReqs.delete(reqId);
          entry.notified = true;
          if (outside) outside(OUTSIDE_LAYER_READ, reqId, -1);
          H.requestFrame();
          return;
        }
        entry.data = res.px;
        entry.notified = true;
        if (outside) outside(OUTSIDE_LAYER_READ, reqId, res.px.byteLength);
        H.requestFrame();
      }, () => {
        if (entry.cancelled || entry.notified || stopped || layerReadReqs.get(reqId) !== entry) return;
        layerReadReqs.delete(reqId);
        entry.notified = true;
        if (outside) outside(OUTSIDE_LAYER_READ, reqId, -1);
        H.requestFrame();
      });
      return reqId;
    }
    const px = new Uint8Array(w * h * 4);
    const n = H.layerReadRgba(lid, px);
    if (n !== px.byteLength) return 0;
    const entry = { layerId: lid, layerGen: 0, deviceGen, cancelled: false, notified: false, data: px, w, h };
    layerReadReqs.set(reqId, entry);
    queueMicrotask(() => {
      if (entry.cancelled || entry.notified || stopped || layerReadReqs.get(reqId) !== entry) return;
      entry.notified = true;
      if (outside) outside(OUTSIDE_LAYER_READ, reqId, px.byteLength);
      H.requestFrame();
    });
    return reqId;
  };
  H.layerReadTake = (reqId, out) => {
    const id = reqId | 0;
    if (id <= 0 || !out || !out.byteLength) return 0;
    const entry = layerReadReqs.get(id);
    if (!entry || entry.cancelled || !entry.data) return 0;
    const n = entry.data.byteLength;
    if (out.byteLength < n) return 0;
    out.set(entry.data);
    entry.data = null;
    layerReadReqs.delete(id);
    return n;
  };
  H.layerReadCancel = (reqId) => {
    const id = reqId | 0;
    const entry = layerReadReqs.get(id);
    if (!entry) return;
    entry.cancelled = true;
    entry.data = null;
    layerReadReqs.delete(id);
  };
  H.layerReadRgbaAsync = async (id) => {
    if (isWgpuActive()) return wgpuLayerReadRgbaAsync(id | 0);
    const L = layers.get(id | 0);
    if (!L || !(L.w > 0) || !(L.h > 0)) return null;
    const px = new Uint8Array(L.w * L.h * 4);
    const n = H.layerReadRgba(id | 0, px);
    return n > 0 ? { w: L.w, h: L.h, px } : null;
  };

  const CUSTOM_VS = `#version 300 es
void main() {
  gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? -3.0 : 1.0, 0.0, 1.0);
}`;
  const CUSTOM_FS_PRE = `#version 300 es
precision highp float;
precision highp int;
uniform vec2 invar_res;
uniform vec4 u_data[16];
uniform vec4 u_flip;
uniform sampler2D u_tex0;
uniform sampler2D u_tex1;
uniform sampler2D u_tex2;
uniform sampler2D u_tex3;
vec4 invar_u(int i) { return u_data[clamp(i, 0, 15)]; }
vec2 _iv_uv(vec2 uv, float fl) { return vec2(uv.x, mix(uv.y, 1.0 - uv.y, fl)); }
vec4 invar_tex0(vec2 uv) { return textureLod(u_tex0, _iv_uv(uv, u_flip.x), 0.0); }
vec4 invar_tex0_lod(vec2 uv, float lod) { return textureLod(u_tex0, _iv_uv(uv, u_flip.x), lod); }
vec4 invar_tex1(vec2 uv) { return textureLod(u_tex1, _iv_uv(uv, u_flip.y), 0.0); }
vec4 invar_tex1_lod(vec2 uv, float lod) { return textureLod(u_tex1, _iv_uv(uv, u_flip.y), lod); }
vec4 invar_tex2(vec2 uv) { return textureLod(u_tex2, _iv_uv(uv, u_flip.z), 0.0); }
vec4 invar_tex2_lod(vec2 uv, float lod) { return textureLod(u_tex2, _iv_uv(uv, u_flip.z), lod); }
vec4 invar_tex3(vec2 uv) { return textureLod(u_tex3, _iv_uv(uv, u_flip.w), 0.0); }
vec4 invar_tex3_lod(vec2 uv, float lod) { return textureLod(u_tex3, _iv_uv(uv, u_flip.w), lod); }
`;
  const CUSTOM_FS_SUF = `
out vec4 _invar_out;
void main() {
  vec2 uv = vec2(gl_FragCoord.x / invar_res.x, 1.0 - gl_FragCoord.y / invar_res.y);
  _invar_out = invar_frag(uv);
}`;

  function buildCustomShader(sh) {
    if (!gl || !sh || !sh.src) return false;
    const vsS = gl.createShader(gl.VERTEX_SHADER);
    gl.shaderSource(vsS, CUSTOM_VS);
    gl.compileShader(vsS);
    if (!gl.getShaderParameter(vsS, gl.COMPILE_STATUS)) {
      gl.deleteShader(vsS);
      return false;
    }
    const fsS = gl.createShader(gl.FRAGMENT_SHADER);
    gl.shaderSource(fsS, CUSTOM_FS_PRE + sh.src + CUSTOM_FS_SUF);
    gl.compileShader(fsS);
    if (!gl.getShaderParameter(fsS, gl.COMPILE_STATUS)) {
      console.error('invar custom shader compile failed:', gl.getShaderInfoLog(fsS));
      gl.deleteShader(vsS);
      gl.deleteShader(fsS);
      return false;
    }
    const p = gl.createProgram();
    gl.attachShader(p, vsS);
    gl.attachShader(p, fsS);
    gl.linkProgram(p);
    gl.deleteShader(vsS);
    gl.deleteShader(fsS);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) {
      console.error('invar custom shader link failed:', gl.getProgramInfoLog(p));
      gl.deleteProgram(p);
      return false;
    }
    if (sh.prog) gl.deleteProgram(sh.prog);
    sh.prog = p;
    sh.uRes = gl.getUniformLocation(p, 'invar_res');
    sh.uData = gl.getUniformLocation(p, 'u_data');
    sh.uFlip = gl.getUniformLocation(p, 'u_flip');
    sh.uTex = [
      gl.getUniformLocation(p, 'u_tex0'),
      gl.getUniformLocation(p, 'u_tex1'),
      gl.getUniformLocation(p, 'u_tex2'),
      gl.getUniformLocation(p, 'u_tex3'),
    ];
    return true;
  }

  function wgpuCustomBackend() {
    const b = wgpuState && !wgpuState.lost ? wgpuState.backend : null;
    return b && typeof b.shaderCreate === 'function' && typeof b.shaderRun === 'function' ? b : null;
  }
  function dropCustomShader(sh) {
    if (!sh) return;
    if (gl && sh.prog) gl.deleteProgram(sh.prog);
    sh.prog = null;
    const b = wgpuCustomBackend();
    if (sh.wgpu && b && typeof b.shaderDestroy === 'function') b.shaderDestroy(sh);
    sh.wgpu = null;
  }

  // (glsl always kept: a shader WebGPU cannot draw, with no WGSL or WGSL the device rejects, falls back to WebGL2 and
  // is drawn from it without the app compiling it again)
  H.shaderCreate = (id, glsl, wgsl = '') => inWin(0, () => {
    if (stopped || !canvas || id <= 0 || typeof glsl !== 'string' || !glsl) return 0;
    const sh = { id, src: glsl, wgsl: typeof wgsl === 'string' ? wgsl : '', prog: null, uRes: null, uData: null, uFlip: null, uTex: [], wgpu: null };
    if (activeBackendKind === 'webgpu' || activeBackendKind === 'pending') {
      // (pending: compiled by WebGPU at its first run, or from glsl if the backend lands on WebGL2)
      const b = activeBackendKind === 'webgpu' ? wgpuCustomBackend() : null;
      if (sh.wgsl && (activeBackendKind === 'pending' || (b && b.shaderCreate(sh)))) {
        dropCustomShader(customShaders.get(id));
        customShaders.set(id, sh);
        return 1;
      }
      sh.wgpu = null;
      if (!fallbackToWebGL2('wgpu-custom-shader', activeBackendKind === 'webgpu' || canvasContextAcquired, true)) return 0;
    }
    if (!gl) return 0;
    if (!buildCustomShader(sh)) return 0;
    dropCustomShader(customShaders.get(id));
    customShaders.set(id, sh);
    return 1;
  }) || 0;

  H.shaderDestroy = (id) => {
    inWin(0, () => {
      const sh = customShaders.get(id);
      if (!sh) return;
      customShaders.delete(id);
      dropCustomShader(sh);
    });
  };

  H.shaderRun = (shaderId, targetLayerId, physW, physH, uniforms, nUniforms, texIds, nTex, flags) => inWin(0, () => {
    if (activeBackendKind === 'webgpu') {
      const sh = customShaders.get(shaderId);
      if (!sh || shaderId <= 0 || targetLayerId <= 0 || physW <= 0 || physH <= 0) return 0;
      const b = wgpuCustomBackend();
      // (-1: the backend fell back to WebGL2, which draws this from its glsl below)
      const r = b && sh.wgsl ? b.shaderRun(sh, targetLayerId, physW, physH, uniforms, nUniforms, texIds, nTex, flags) : -1;
      if (r !== -1) return r ? 1 : 0;
      // no WGSL, a backend module without custom shaders (created while pending), or a pipeline it could not make
      if (activeBackendKind === 'webgpu' && !fallbackToWebGL2('wgpu-custom-shader', true, true)) return 0;
    }
    if (activeBackendKind === 'pending') return 0;
    if (!gl || shaderId <= 0 || targetLayerId <= 0 || physW <= 0 || physH <= 0) return 0;
    const nt = Math.min(4, Math.max(0, nTex | 0));
    const targetTid = LAYER_TEX + targetLayerId;
    for (let i = 0; i < nt; i++) {
      const tid = texIds[i] | 0;
      if (tid === targetTid) return 0;
      if (tid >= LAYER_TEX) {
        const srcL = layers.get(tid - LAYER_TEX);
        if (!srcL || !srcL.tex) return 0;
      }
    }
    const sh = customShaders.get(shaderId);
    if (!sh) return 0;
    if (!sh.prog && !buildCustomShader(sh)) return 0;

    if (shaderF16Ok === null) {
      shaderF16Ok = !!gl.getExtension('EXT_color_buffer_float');
    }
    let L = layers.get(targetLayerId);
    const resized = !L || L.w !== physW || L.h !== physH;
    const f16Oom = !resized && !!L.f16Oom;
    const wantF16 = ((flags & 1) !== 0) && shaderF16Ok && !f16Oom;
    const mipmaps = (flags & 2) !== 0;
    if (resized || L.isF16 !== wantF16 || !!L.mipmaps !== mipmaps) {
      const levels = mipmaps ? 32 - Math.clz32(Math.max(physW, physH)) : 1;
      if (L) {
        if (L.fb) gl.deleteFramebuffer(L.fb);
        if (L.tex) gl.deleteTexture(L.tex);
      }
      let useF16 = wantF16;
      let hitF16Oom = false;
      let tex = null, fb = null;
      if (useF16) {
        glDrainError(gl);
        tex = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, tex);
        gl.texStorage2D(gl.TEXTURE_2D, levels, gl.RGBA16F, physW, physH);
        let sawOom = false, sawErr = false, e;
        while ((e = gl.getError()) !== gl.NO_ERROR) {
          if (e === gl.OUT_OF_MEMORY) sawOom = true;
          else sawErr = true;
        }
        let status = gl.FRAMEBUFFER_UNSUPPORTED;
        if (!sawOom && !sawErr) {
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, mipmaps ? gl.LINEAR_MIPMAP_LINEAR : gl.LINEAR);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
          fb = gl.createFramebuffer();
          gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
          gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
          while ((e = gl.getError()) !== gl.NO_ERROR) {
            if (e === gl.OUT_OF_MEMORY) sawOom = true;
            else sawErr = true;
          }
          if (!sawOom && !sawErr) status = gl.checkFramebufferStatus(gl.FRAMEBUFFER);
        }
        if (sawOom || sawErr || status !== gl.FRAMEBUFFER_COMPLETE) {
          if (fb) gl.deleteFramebuffer(fb);
          if (tex) gl.deleteTexture(tex);
          tex = null; fb = null;
          useF16 = false;
          // Transient OUT_OF_MEMORY sticks per-layer until resize without poisoning other layers.
          if (sawOom && !sawErr) hitF16Oom = true;
          else shaderF16Ok = false;
          while (gl.getError() !== gl.NO_ERROR) {}
        }
      }
      if (!tex) {
        tex = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, tex);
        gl.texStorage2D(gl.TEXTURE_2D, levels, gl.RGBA8, physW, physH);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, mipmaps ? gl.LINEAR_MIPMAP_LINEAR : gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        fb = gl.createFramebuffer();
        gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
        if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
          gl.deleteFramebuffer(fb);
          gl.deleteTexture(tex);
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          return 0;
        }
      }
      L = { tex, fb, w: physW, h: physH, isF16: useF16, mipmaps, f16Oom: hitF16Oom };
      layers.set(targetLayerId, L);
    }

    if (!shaderVao) shaderVao = gl.createVertexArray();
    shaderUBuf.fill(0);
    const nu = Math.min(64, Math.max(0, nUniforms | 0));
    for (let i = 0; i < nu; i++) shaderUBuf[i] = uniforms[i];
    shaderFlipBuf.fill(0);
    const inTex = [standTex, standTex, standTex, standTex];
    for (let i = 0; i < nt; i++) {
      const tid = texIds[i] | 0;
      if (tid <= 0) continue;
      const src = texSourceOf(tid);
      if (src && src.tex) {
        inTex[i] = src.tex;
        if (tid > LAYER_TEX) shaderFlipBuf[i] = 1.0;
      }
    }

    gl.bindFramebuffer(gl.FRAMEBUFFER, L.fb);
    gl.viewport(0, 0, physW, physH);
    gl.disable(gl.SCISSOR_TEST);
    gl.disable(gl.BLEND);
    useGl(sh.prog);
    if (sh.uRes) gl.uniform2f(sh.uRes, physW, physH);
    if (sh.uData) gl.uniform4fv(sh.uData, shaderUBuf);
    if (sh.uFlip) gl.uniform4fv(sh.uFlip, shaderFlipBuf);
    for (let i = 0; i < 4; i++) {
      gl.activeTexture(gl.TEXTURE0 + i);
      gl.bindTexture(gl.TEXTURE_2D, inTex[i]);
      if (sh.uTex[i]) gl.uniform1i(sh.uTex[i], i);
    }
    gl.bindVertexArray(shaderVao);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    if (mipmaps) {
      gl.bindTexture(gl.TEXTURE_2D, L.tex);
      gl.generateMipmap(gl.TEXTURE_2D);
    }
    for (let i = 0; i < 4; i++) {
      gl.activeTexture(gl.TEXTURE0 + i);
      gl.bindTexture(gl.TEXTURE_2D, standTex);
    }
    gl.activeTexture(gl.TEXTURE0);
    gl.bindVertexArray(null);
    useGl(null);
    gl.enable(gl.BLEND);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    progNow = null;
    progGen++;
    L.gamutP3 = undefined;
    slotsForget(LAYER_TEX + targetLayerId);
    slotsInvalidateLayer(LAYER_TEX + targetLayerId);
    cvOk = false;
    return 1;
  }) || 0;

  let meshGlCtx = null;
  let meshProg = null, meshVao = null, meshVbo = null, meshIbo = null;
  let meshLoc = null;
  function ensureMeshProg() {
    if (meshGlCtx === gl && meshProg && meshVao && meshVbo && meshIbo) return true;
    meshGlCtx = null; meshProg = null; meshVao = null; meshVbo = null; meshIbo = null; meshLoc = null;
    const vsSrc = `#version 300 es
precision highp float;
layout(location=0) in vec2 a_pos;
layout(location=1) in vec2 a_uv;
uniform vec4 u_view;
out vec2 v_uv;
out vec2 v_ndc;
void main() {
  vec2 p = vec2((a_pos.x - u_view.x) * u_view.z, -(a_pos.y - u_view.y) * u_view.w);
  gl_Position = vec4(p, 0.0, 1.0);
  v_uv = a_uv;
  v_ndc = p;
}`;
    const fsSrc = `#version 300 es
precision highp float;
in vec2 v_uv;
in vec2 v_ndc;
uniform vec4 u_sel1;
uniform vec4 u_sel2;
uniform vec4 u_tint;
uniform vec4 u_params;
uniform vec2 u_flip;
uniform sampler2D u_t0;
uniform sampler2D u_t1;
out vec4 o_col;
void main() {
  vec2 uv0 = vec2(v_uv.x, u_flip.x > 0.5 ? (1.0 - v_uv.y) : v_uv.y);
  vec4 c = u_params.y > 0.5 ? texture(u_t0, uv0) : vec4(1.0);
  c = vec4(c.rgb * u_tint.rgb, c.a);
  float mode = u_params.x;
  float alpha = u_tint.a;
  if (mode > 1.5) {
    float a = c.a * alpha;
    o_col = vec4(a, a, a, a);
    return;
  }
  float f = 1.0;
  float s1 = dot(u_sel1, vec4(1.0));
  float s2 = dot(u_sel2, vec4(1.0));
  if (s1 > 0.5 || s2 > 0.5) {
    vec2 scr = vec2(v_ndc.x * 0.5 + 0.5, u_flip.y > 0.5 ? (v_ndc.y * 0.5 + 0.5) : (0.5 - v_ndc.y * 0.5));
    vec4 m = texture(u_t1, clamp(scr, vec2(0.0), vec2(1.0)));
    if (s1 > 0.5) f *= dot(m, u_sel1);
    if (s2 > 0.5) f *= dot(m, u_sel2);
  }
  c *= alpha * f;
  if (mode > 0.5) {
    o_col = vec4(vec3(1.0 - c.a) + c.rgb, 1.0);
    return;
  }
  o_col = c;
}`;
    const vs = gl.createShader(gl.VERTEX_SHADER);
    gl.shaderSource(vs, vsSrc);
    gl.compileShader(vs);
    if (!gl.getShaderParameter(vs, gl.COMPILE_STATUS)) { gl.deleteShader(vs); return false; }
    const fs = gl.createShader(gl.FRAGMENT_SHADER);
    gl.shaderSource(fs, fsSrc);
    gl.compileShader(fs);
    if (!gl.getShaderParameter(fs, gl.COMPILE_STATUS)) { gl.deleteShader(vs); gl.deleteShader(fs); return false; }
    const p = gl.createProgram();
    gl.attachShader(p, vs);
    gl.attachShader(p, fs);
    gl.linkProgram(p);
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) { gl.deleteProgram(p); return false; }
    meshProg = p;
    meshLoc = {
      view: gl.getUniformLocation(p, 'u_view'),
      sel1: gl.getUniformLocation(p, 'u_sel1'),
      sel2: gl.getUniformLocation(p, 'u_sel2'),
      tint: gl.getUniformLocation(p, 'u_tint'),
      params: gl.getUniformLocation(p, 'u_params'),
      flip: gl.getUniformLocation(p, 'u_flip'),
      t0: gl.getUniformLocation(p, 'u_t0'),
      t1: gl.getUniformLocation(p, 'u_t1'),
    };
    meshVao = gl.createVertexArray();
    meshVbo = gl.createBuffer();
    meshIbo = gl.createBuffer();
    meshGlCtx = gl;
    return true;
  }

  function meshExactInt(v) {
    if (!Number.isFinite(v) || v < -16777216 || v > 16777216) return null;
    const i = v | 0;
    return i === v ? i : null;
  }

  H.meshDrawBatch = (targetLayerId, physW, physH, clear, verts, nVerts, indices, nIndices, cmds, nCmds) => inWin(0, () => {
    if (activeBackendKind === 'webgpu') {
      return (wgpuState && wgpuState.backend && wgpuState.backend.meshDrawBatch(targetLayerId, physW, physH, clear, verts, nVerts, indices, nIndices, cmds, nCmds)) ? 1 : 0;
    }
    if (!gl || targetLayerId <= 0 || physW <= 0 || physH <= 0) return 0;
    if (nVerts < 0 || nIndices < 0 || nCmds < 0) return 0;
    if (nVerts > 0 && (!verts || verts.length < nVerts * 4)) return 0;
    if (nIndices > 0 && (!indices || indices.length < nIndices)) return 0;
    if (nCmds > 0 && (!cmds || cmds.length < nCmds * 24)) return 0;
    const targetTid = LAYER_TEX + targetLayerId;
    for (let i = 0; i < nCmds; i++) {
      const b = i * 24;
      const io = meshExactInt(cmds[b]);
      const ic = meshExactInt(cmds[b + 1]);
      const bv = meshExactInt(cmds[b + 2]);
      const t0 = meshExactInt(cmds[b + 3]);
      const t1 = meshExactInt(cmds[b + 4]);
      const bm = meshExactInt(cmds[b + 5]);
      const sm = meshExactInt(cmds[b + 6]);
      if (io === null || ic === null || bv === null || t0 === null || t1 === null || bm === null || sm === null) return 0;
      if (t0 === targetTid || t1 === targetTid) return 0;
      if (bm < 0 || bm > 6 || sm < 0 || sm > 2) return 0;
      if (ic < 3 || io < 0 || ic > nIndices - io || bv < 0 || bv >= nVerts) return 0;
      const maxRel = nVerts - bv;
      for (let k = 0; k < ic; k++) {
        const idx = indices[io + k];
        if (idx < 0 || idx >= maxRel) return 0;
      }
    }
    if (!ensureMeshProg()) return 0;
    let L = layers.get(targetLayerId);
    if (L && L.isF16) return 0;
    let fresh = false;
    if (!L || L.w !== physW || L.h !== physH) {
      fresh = true;
      if (L) {
        if (L.fb) gl.deleteFramebuffer(L.fb);
        if (L.tex) gl.deleteTexture(L.tex);
      }
      const tex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, physW, physH);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      const fb = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
      if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
        gl.deleteFramebuffer(fb);
        gl.deleteTexture(tex);
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        return 0;
      }
      L = { tex, fb, w: physW, h: physH, isF16: false, f16Oom: false };
      layers.set(targetLayerId, L);
    }
    gl.bindFramebuffer(gl.FRAMEBUFFER, L.fb);
    gl.viewport(0, 0, physW, physH);
    gl.disable(gl.SCISSOR_TEST);
    gl.disable(gl.CULL_FACE);
    gl.colorMask(true, true, true, true);
    if (clear || fresh) {
      gl.clearColor(0, 0, 0, 0);
      gl.clear(gl.COLOR_BUFFER_BIT);
    }
    if (nCmds > 0 && nVerts > 0 && nIndices > 0 && verts && indices) {
      gl.enable(gl.BLEND);
      useGl(meshProg);
      gl.bindVertexArray(meshVao);
      gl.bindBuffer(gl.ARRAY_BUFFER, meshVbo);
      gl.bufferData(gl.ARRAY_BUFFER, verts.subarray(0, nVerts * 4), gl.STREAM_DRAW);
      gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, meshIbo);
      gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, indices.subarray(0, nIndices), gl.STREAM_DRAW);
      gl.enableVertexAttribArray(0);
      gl.enableVertexAttribArray(1);
      if (meshLoc.t0) gl.uniform1i(meshLoc.t0, 0);
      if (meshLoc.t1) gl.uniform1i(meshLoc.t1, 1);
      let curBm = -1;
      let curBv = -1;
      for (let i = 0; i < nCmds; i++) {
        const b = i * 24;
        const io = cmds[b] | 0;
        const ic = cmds[b + 1] | 0;
        const bv = cmds[b + 2] | 0;
        if (ic < 3 || io < 0 || io + ic > nIndices || bv < 0 || bv >= nVerts) continue;
        const t0 = cmds[b + 3] | 0;
        const t1 = cmds[b + 4] | 0;
        let bm = cmds[b + 5] | 0;
        if (bm < 0 || bm > 6) bm = 0;
        if (bm !== curBm) {
          if (bm === 0) {
            gl.colorMask(true, true, true, true);
            gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
            gl.blendFuncSeparate(gl.ONE, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          } else if (bm === 1) {
            gl.colorMask(true, true, true, true);
            gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
            gl.blendFuncSeparate(gl.DST_COLOR, gl.ZERO, gl.ZERO, gl.ONE);
          } else if (bm === 2) {
            gl.colorMask(true, true, true, true);
            gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
            gl.blendFuncSeparate(gl.ONE, gl.ONE, gl.ONE, gl.ONE);
          } else {
            gl.colorMask(bm === 3, bm === 4, bm === 5, bm === 6);
            gl.blendEquationSeparate(gl.MAX, gl.MAX);
            gl.blendFuncSeparate(gl.ONE, gl.ONE, gl.ONE, gl.ONE);
          }
          curBm = bm;
        }
        if (bv !== curBv) {
          const baseOff = bv * 16;
          gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 16, baseOff);
          gl.vertexAttribPointer(1, 2, gl.FLOAT, false, 16, baseOff + 8);
          curBv = bv;
        }
        if (meshLoc.view) gl.uniform4f(meshLoc.view, cmds[b + 8], cmds[b + 9], cmds[b + 10], cmds[b + 11]);
        if (meshLoc.sel1) gl.uniform4f(meshLoc.sel1, cmds[b + 12], cmds[b + 13], cmds[b + 14], cmds[b + 15]);
        if (meshLoc.sel2) gl.uniform4f(meshLoc.sel2, cmds[b + 16], cmds[b + 17], cmds[b + 18], cmds[b + 19]);
        if (meshLoc.tint) gl.uniform4f(meshLoc.tint, cmds[b + 20], cmds[b + 21], cmds[b + 22], cmds[b + 7]);
        if (meshLoc.params) gl.uniform4f(meshLoc.params, cmds[b + 6], t0 > 0 ? 1.0 : 0.0, 0.0, 0.0);
        if (meshLoc.flip) gl.uniform2f(meshLoc.flip, t0 > LAYER_TEX ? 1.0 : 0.0, t1 > LAYER_TEX ? 1.0 : 0.0);
        const s0 = t0 > 0 ? texSourceOf(t0) : null;
        const s1 = t1 > 0 ? texSourceOf(t1) : null;
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, (s0 && s0.tex) ? s0.tex : standTex);
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, (s1 && s1.tex) ? s1.tex : standTex);
        gl.drawElements(gl.TRIANGLES, ic, gl.UNSIGNED_INT, io * 4);
      }
      gl.activeTexture(gl.TEXTURE1);
      gl.bindTexture(gl.TEXTURE_2D, standTex);
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, standTex);
      gl.bindVertexArray(null);
      gl.bindBuffer(gl.ARRAY_BUFFER, null);
      gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, null);
      useGl(null);
    }
    gl.colorMask(true, true, true, true);
    gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
    gl.blendFuncSeparate(gl.ONE, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
    gl.enable(gl.BLEND);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    if (L.mipmaps) {
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, L.tex);
      gl.generateMipmap(gl.TEXTURE_2D);
      gl.bindTexture(gl.TEXTURE_2D, standTex);
    }
    progNow = null;
    progGen++;
    L.gamutP3 = undefined;
    slotsForget(LAYER_TEX + targetLayerId);
    slotsInvalidateLayer(LAYER_TEX + targetLayerId);
    cvOk = false;
    return 1;
  }) || 0;

  // ---- Live microphone amplitude & multi-band capture (getUserMedia + Web Audio AnalyserNode + 512-pt FFT) ----
  const MIC_WIN = 512;
  const MIC_MAX_BANDS = 16;
  const micHann = new Float64Array(MIC_WIN);
  let micHannSumSq = 0;
  for (let i = 0; i < MIC_WIN; i++) {
    const w = 0.5 * (1 - Math.cos((2 * Math.PI * i) / (MIC_WIN - 1)));
    micHann[i] = w;
    micHannSumSq += w * w;
  }
  const micFftNorm = 0.5 * Math.sqrt(MIC_WIN * micHannSumSq);
  const micRe = new Float64Array(MIC_WIN);
  const micIm = new Float64Array(MIC_WIN);
  const micTimeBuf = new Float32Array(MIC_WIN);
  const micBands = new Float64Array(MIC_MAX_BANDS);
  const micBandLo = new Int32Array(MIC_MAX_BANDS);
  const micBandHi = new Int32Array(MIC_MAX_BANDS);
  let micState = 0;
  let micSeq = 0;
  let micNumBands = 8;
  let micRms = 0;
  let micPeak = 0;
  let micGen = 0;
  let micStream = null;
  let micCtx = null;
  let micAnalyser = null;
  let micRaf = 0;
  let micDcX = 0;
  let micDcY = 0;
  let micGestureCleanup = null;
  const MIC_PCM_RATE = 16000;
  const MIC_PCM_CAP = 16000;
  const micPcmRing = new Int16Array(MIC_PCM_CAP);
  let micPcmRead = 0;
  let micPcmWrite = 0;
  let micPcmCount = 0;
  let micPcmPhase = 0;
  let micPcmPrev = 0;
  let micPcmHasPrev = false;
  let micPcmDcX = 0;
  let micPcmDcY = 0;
  let micPcmLpRate = 0;
  let micLp1B0 = 1, micLp1B1 = 0, micLp1B2 = 0, micLp1A1 = 0, micLp1A2 = 0;
  let micLp2B0 = 1, micLp2B1 = 0, micLp2B2 = 0, micLp2A1 = 0, micLp2A2 = 0;
  let micLp1X1 = 0, micLp1X2 = 0, micLp1Y1 = 0, micLp1Y2 = 0;
  let micLp2X1 = 0, micLp2X2 = 0, micLp2Y1 = 0, micLp2Y2 = 0;
  let micProcNode = null;
  let micWorkletNode = null;
  let micWorkletUrl = null;
  let micSinkGain = null;

  function micRecomputeBands(sr, nb) {
    const rate = sr >= 8000 && sr <= 192000 ? sr : 48000;
    let fMin = 85;
    let fMax = Math.min(6400, rate * 0.45);
    if (fMin > fMax * 0.5) fMin = fMax * 0.5;
    const maxBin = (MIC_WIN >> 1) - 1;
    const ratio = fMax / fMin;
    const binHz = rate / MIC_WIN;
    let prevHi = 0;
    for (let k = 0; k < nb; k++) {
      const rem = nb - 1 - k;
      let b0 = k === 0 ? 1 : prevHi + 1;
      if (b0 > maxBin - rem) b0 = maxBin - rem;
      if (b0 < 1) b0 = 1;
      const f1 = fMin * Math.pow(ratio, (k + 1) / nb);
      let b1 = Math.floor(f1 / binHz + 0.5);
      if (b1 < b0) b1 = b0;
      if (b1 > maxBin - rem) b1 = maxBin - rem;
      micBandLo[k] = b0;
      micBandHi[k] = b1;
      prevHi = b1;
    }
  }

  function micFft512(re, im) {
    const n = MIC_WIN;
    for (let i = 1, j = 0; i < n; i++) {
      let bit = n >> 1;
      for (; j & bit; bit >>= 1) j ^= bit;
      j ^= bit;
      if (i < j) {
        const tr = re[i]; re[i] = re[j]; re[j] = tr;
        const ti = im[i]; im[i] = im[j]; im[j] = ti;
      }
    }
    for (let len = 2; len <= n; len <<= 1) {
      const ang = (-2 * Math.PI) / len;
      const wlenR = Math.cos(ang);
      const wlenI = Math.sin(ang);
      const half = len >> 1;
      for (let i = 0; i < n; i += len) {
        let wr = 1, wi = 0;
        for (let j = 0; j < half; j++) {
          const u = i + j;
          const v = u + half;
          const vr = re[v] * wr - im[v] * wi;
          const vi = re[v] * wi + im[v] * wr;
          re[v] = re[u] - vr;
          im[v] = im[u] - vi;
          re[u] += vr;
          im[u] += vi;
          const nwr = wr * wlenR - wi * wlenI;
          wi = wr * wlenI + wi * wlenR;
          wr = nwr;
        }
      }
    }
  }

  function micZeroLevels() {
    micRms = 0;
    micPeak = 0;
    micBands.fill(0);
    micDcX = 0;
    micDcY = 0;
    micPcmRead = 0;
    micPcmWrite = 0;
    micPcmCount = 0;
    micPcmPhase = 0;
    micPcmPrev = 0;
    micPcmHasPrev = false;
    micPcmDcX = 0;
    micPcmDcY = 0;
    micLp1X1 = 0; micLp1X2 = 0; micLp1Y1 = 0; micLp1Y2 = 0;
    micLp2X1 = 0; micLp2X2 = 0; micLp2Y1 = 0; micLp2Y2 = 0;
  }

  function micBiquadLpf(sr, fc, q) {
    const w0 = (2 * Math.PI * fc) / sr;
    const cw = Math.cos(w0);
    const sw = Math.sin(w0);
    const alpha = sw / (2 * q);
    const a0 = 1 + alpha;
    return [((1 - cw) * 0.5) / a0, (1 - cw) / a0, ((1 - cw) * 0.5) / a0, (-2 * cw) / a0, (1 - alpha) / a0];
  }

  function micPushPcmBlock(ch0, sr) {
    const rate = sr >= 8000 && sr <= 192000 ? sr : 48000;
    const needLp = rate > MIC_PCM_RATE;
    if (needLp && micPcmLpRate !== rate) {
      const fc = Math.min(6500, rate * 0.45);
      [micLp1B0, micLp1B1, micLp1B2, micLp1A1, micLp1A2] = micBiquadLpf(rate, fc, 0.541196100146197);
      [micLp2B0, micLp2B1, micLp2B2, micLp2A1, micLp2A2] = micBiquadLpf(rate, fc, 1.3065629648763766);
      micPcmLpRate = rate;
    }
    const step = MIC_PCM_RATE / rate;
    for (let i = 0; i < ch0.length; i++) {
      let raw = ch0[i];
      if (!Number.isFinite(raw)) raw = 0;
      else if (raw > 4) raw = 4;
      else if (raw < -4) raw = -4;
      const y = raw - micPcmDcX + 0.995 * micPcmDcY;
      micPcmDcX = raw;
      micPcmDcY = y;
      let fy = y;
      if (needLp) {
        const y1 = micLp1B0 * fy + micLp1B1 * micLp1X1 + micLp1B2 * micLp1X2 - micLp1A1 * micLp1Y1 - micLp1A2 * micLp1Y2;
        micLp1X2 = micLp1X1; micLp1X1 = fy;
        micLp1Y2 = micLp1Y1; micLp1Y1 = y1;
        const y2 = micLp2B0 * y1 + micLp2B1 * micLp2X1 + micLp2B2 * micLp2X2 - micLp2A1 * micLp2Y1 - micLp2A2 * micLp2Y2;
        micLp2X2 = micLp2X1; micLp2X1 = y1;
        micLp2Y2 = micLp2Y1; micLp2Y1 = y2;
        fy = y2;
      }
      if (!micPcmHasPrev) {
        micPcmPrev = fy;
        micPcmHasPrev = true;
        micPcmPhase = 0;
      }
      micPcmPhase += step;
      while (micPcmPhase >= 1) {
        micPcmPhase -= 1;
        let frac = step > 0 ? 1 - micPcmPhase / step : 1;
        if (frac < 0) frac = 0;
        else if (frac > 1) frac = 1;
        let s = micPcmPrev + (fy - micPcmPrev) * frac;
        if (s > 1) s = 1;
        else if (s < -1) s = -1;
        let q = Math.floor(s * 32767 + 0.5);
        if (q > 32767) q = 32767;
        else if (q < -32768) q = -32768;
        if (micPcmCount >= MIC_PCM_CAP) {
          micPcmRead = (micPcmRead + 1) % MIC_PCM_CAP;
          micPcmCount = MIC_PCM_CAP - 1;
        }
        micPcmRing[micPcmWrite] = q;
        micPcmWrite = (micPcmWrite + 1) % MIC_PCM_CAP;
        micPcmCount++;
      }
      micPcmPrev = fy;
    }
  }

  function micTeardown() {
    if (micWorkletNode) {
      try { micWorkletNode.port.onmessage = null; micWorkletNode.disconnect(); } catch (_) {}
      micWorkletNode = null;
    }
    if (micWorkletUrl) {
      try { URL.revokeObjectURL(micWorkletUrl); } catch (_) {}
      micWorkletUrl = null;
    }
    if (micProcNode) {
      try { micProcNode.onaudioprocess = null; micProcNode.disconnect(); } catch (_) {}
      micProcNode = null;
    }
    if (micSinkGain) {
      try { micSinkGain.disconnect(); } catch (_) {}
      micSinkGain = null;
    }
    if (micGestureCleanup) {
      micGestureCleanup();
      micGestureCleanup = null;
    }
    if (micRaf) {
      cancelAnimationFrame(micRaf);
      micRaf = 0;
    }
    if (micStream) {
      for (const tr of micStream.getTracks()) {
        try { tr.stop(); } catch (_) {}
      }
      micStream = null;
    }
    micAnalyser = null;
    if (micCtx) {
      const c = micCtx;
      micCtx = null;
      try { c.close().catch(() => {}); } catch (_) {}
    }
  }

  function micNotify() {
    if (outside) outside(OUTSIDE_MIC, micState, micSeq);
    H.requestFrame();
  }

  function micSetState(st) {
    micState = st;
    if (st !== 2) micZeroLevels();
    micSeq++;
    micNotify();
  }

  function micPump(gen) {
    if (stopped || gen !== micGen || micState !== 2 || !micAnalyser) return;
    micAnalyser.getFloatTimeDomainData(micTimeBuf);
    let sumSq = 0;
    let peak = 0;
    for (let i = 0; i < MIC_WIN; i++) {
      let raw = micTimeBuf[i];
      if (!Number.isFinite(raw)) raw = 0;
      else if (raw > 4) raw = 4;
      else if (raw < -4) raw = -4;
      const y = raw - micDcX + 0.995 * micDcY;
      micDcX = raw;
      micDcY = y;
      sumSq += y * y;
      const a = Math.abs(y);
      if (a > peak) peak = a;
      micRe[i] = y * micHann[i];
      micIm[i] = 0;
    }
    micRms = Math.min(1, Math.max(0, Math.sqrt(sumSq / MIC_WIN)));
    micPeak = Math.min(1, Math.max(0, peak));
    micFft512(micRe, micIm);
    for (let k = 0; k < micNumBands; k++) {
      const b0 = micBandLo[k];
      const b1 = micBandHi[k];
      let e = 0;
      for (let b = b0; b <= b1; b++) e += micRe[b] * micRe[b] + micIm[b] * micIm[b];
      micBands[k] = Math.min(1, Math.max(0, e > 0 ? Math.sqrt(e) / micFftNorm : 0));
    }
    micSeq++;
    micNotify();
    micRaf = requestAnimationFrame(() => micPump(gen));
  }

  H.micStart = (bands) => {
    if (stopped) return 0;
    const nb = Math.max(1, Math.min(MIC_MAX_BANDS, bands | 0));
    micGen++;
    const gen = micGen;
    micTeardown();
    micNumBands = nb;
    micZeroLevels();
    micState = 1; // STARTING
    micSeq++;
    const md = typeof navigator !== 'undefined' ? navigator.mediaDevices : null;
    if (!md || typeof md.getUserMedia !== 'function') {
      queueMicrotask(() => {
        if (!stopped && gen === micGen) micSetState(4); // UNAVAILABLE
      });
      return 0;
    }
    const openStream = () => md.getUserMedia({
      audio: { echoCancellation: false, noiseSuppression: false, autoGainControl: false },
    }).catch((err) => {
      if (stopped || gen !== micGen) throw err;
      if (err && err.name === 'OverconstrainedError') return md.getUserMedia({ audio: true });
      throw err;
    });
    openStream().then((stream) => {
      if (stopped || gen !== micGen) {
        for (const tr of stream.getTracks()) {
          try { tr.stop(); } catch (_) {}
        }
        return;
      }
      const AC = typeof AudioContext !== 'undefined' ? AudioContext : (typeof webkitAudioContext !== 'undefined' ? webkitAudioContext : null);
      if (!AC) {
        for (const tr of stream.getTracks()) {
          try { tr.stop(); } catch (_) {}
        }
        micSetState(4);
        return;
      }
      const ctx = new AC();
      const src = ctx.createMediaStreamSource(stream);
      const analyser = ctx.createAnalyser();
      analyser.fftSize = MIC_WIN;
      analyser.smoothingTimeConstant = 0;
      src.connect(analyser);
      const attachScriptProc = () => {
        if (typeof ctx.createScriptProcessor !== 'function') return false;
        try {
          const proc = ctx.createScriptProcessor(2048, 1, 1);
          const sink = ctx.createGain();
          sink.gain.value = 0;
          proc.onaudioprocess = (ev) => {
            if (gen !== micGen || micState !== 2) return;
            const buf = ev.inputBuffer;
            if (buf && buf.numberOfChannels > 0) {
              micPushPcmBlock(buf.getChannelData(0), ctx.sampleRate || 48000);
            }
          };
          src.connect(proc);
          proc.connect(sink);
          sink.connect(ctx.destination);
          micProcNode = proc;
          micSinkGain = sink;
          return true;
        } catch (err) {
          console.warn('invar: mic ScriptProcessor PCM capture failed', err);
          return false;
        }
      };
      const hasWorklet = !!(ctx.audioWorklet && typeof ctx.audioWorklet.addModule === 'function'
        && typeof AudioWorkletNode === 'function' && typeof Blob === 'function'
        && typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function');
      if (hasWorklet) {
        const workletSrc = 'class InvarMicPcm extends AudioWorkletProcessor{process(i){const chs=i[0];if(!chs||!chs.length)return true;const c0=chs[0];if(!c0||!c0.length)return true;if(chs.length===1){this.port.postMessage(c0);return true;}const n=c0.length,m=new Float32Array(n),inv=1/chs.length;for(let c=0;c<chs.length;c++){const s=chs[c];if(!s)continue;for(let k=0;k<n;k++)m[k]+=s[k]*inv;}this.port.postMessage(m);return true;}}registerProcessor("invar-mic-pcm",InvarMicPcm);';
        const url = URL.createObjectURL(new Blob([workletSrc], { type: 'application/javascript' }));
        micWorkletUrl = url;
        ctx.audioWorklet.addModule(url).then(() => {
          if (gen !== micGen || !micCtx) return;
          const node = new AudioWorkletNode(ctx, 'invar-mic-pcm');
          const sink = ctx.createGain();
          sink.gain.value = 0;
          node.port.onmessage = (ev) => {
            if (gen !== micGen || micState !== 2) return;
            if (ev.data && ev.data.length) micPushPcmBlock(ev.data, ctx.sampleRate || 48000);
          };
          src.connect(node);
          node.connect(sink);
          sink.connect(ctx.destination);
          micWorkletNode = node;
          micSinkGain = sink;
        }).catch(() => {
          if (gen !== micGen || !micCtx) return;
          if (!attachScriptProc()) console.warn('invar: mic PCM capture unavailable (AudioWorklet and ScriptProcessor failed)');
        });
      } else if (!attachScriptProc()) {
        console.warn('invar: mic PCM capture unavailable in this browser context');
      }
      micStream = stream;
      micCtx = ctx;
      micAnalyser = analyser;
      micRecomputeBands(ctx.sampleRate || 48000, micNumBands);
      for (const tr of stream.getAudioTracks()) {
        tr.addEventListener('ended', () => {
          if (gen === micGen && (micState === 1 || micState === 2)) {
            micTeardown();
            micSetState(5);
          }
        }, { once: true });
      }
      const beginActive = () => {
        if (stopped || gen !== micGen || micState === 2 || !micCtx || micCtx.state !== 'running') return;
        if (micGestureCleanup) {
          micGestureCleanup();
          micGestureCleanup = null;
        }
        micSetState(2); // ACTIVE
        micRaf = requestAnimationFrame(() => micPump(gen));
      };
      if (ctx.state === 'running') {
        beginActive();
      } else {
        const tryResume = () => {
          if (gen !== micGen || !micCtx) return;
          if (typeof micCtx.resume === 'function') {
            micCtx.resume().then(() => beginActive()).catch(() => {});
          }
        };
        if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
          const onGesture = () => tryResume();
          window.addEventListener('pointerdown', onGesture, { passive: true });
          window.addEventListener('keydown', onGesture, { passive: true });
          micGestureCleanup = () => {
            window.removeEventListener('pointerdown', onGesture);
            window.removeEventListener('keydown', onGesture);
          };
        }
        tryResume();
      }
    }).catch((err) => {
      if (stopped || gen !== micGen) return;
      const name = err && err.name ? err.name : '';
      if (name === 'NotAllowedError' || name === 'PermissionDeniedError' || name === 'SecurityError') {
        micSetState(3); // DENIED
      } else if (name === 'NotFoundError' || name === 'DevicesNotFoundError') {
        micSetState(4); // UNAVAILABLE
      } else {
        micSetState(5); // ERROR
      }
    });
    return 1;
  };

  H.micStop = () => {
    micGen++;
    micTeardown();
    micState = 0;
    micZeroLevels();
    micSeq++;
  };

  H.micPoll = (out, maxLen) => {
    if (!out || maxLen < 4) return 0;
    const nb = Math.min(micNumBands, Math.max(0, (maxLen | 0) - 4));
    out[0] = micState;
    out[1] = micSeq;
    out[2] = micRms;
    out[3] = micPeak;
    for (let k = 0; k < nb; k++) out[4 + k] = micBands[k];
    return 4 + nb;
  };

  H.micReadPcm = (out, maxLen) => {
    if (!out || maxLen < 2 || micPcmCount <= 0) return 0;
    const maxSamples = (maxLen | 0) >> 1;
    const n = Math.min(micPcmCount, maxSamples);
    for (let i = 0; i < n; i++) {
      const u = micPcmRing[micPcmRead] & 0xffff;
      micPcmRead = (micPcmRead + 1) % MIC_PCM_CAP;
      out[i * 2] = u & 0xff;
      out[i * 2 + 1] = (u >> 8) & 0xff;
    }
    micPcmCount -= n;
    return n * 2;
  };

  // ---- Device orientation / tilt stream (`DeviceOrientationEvent`, iOS Safari requestPermission) ----
  const TILT_DEG2RAD = Math.PI / 180;
  let tiltGen = 0;
  let tiltState = 0; // 0 IDLE, 1 STARTING, 2 ACTIVE, 3 DENIED, 4 UNAVAILABLE, 5 ERROR
  let tiltSeq = 0;
  let tiltPitch = 0;
  let tiltRoll = 0;
  let tiltYaw = 0;
  let tiltListener = null;
  let tiltLastMs = -1;
  let tiltProbeTimer = 0;

  function tiltZero() {
    tiltPitch = 0;
    tiltRoll = 0;
    tiltYaw = 0;
  }

  function tiltClearProbeTimer() {
    if (tiltProbeTimer) {
      try { clearTimeout(tiltProbeTimer); } catch (_) {}
      tiltProbeTimer = 0;
    }
  }

  function tiltTeardown() {
    tiltClearProbeTimer();
    if (tiltListener && typeof window !== 'undefined' && typeof window.removeEventListener === 'function') {
      try { window.removeEventListener('deviceorientation', tiltListener); } catch (_) {}
    }
    tiltListener = null;
    tiltLastMs = -1;
  }

  function tiltNotify() {
    if (outside) outside(OUTSIDE_TILT, tiltState, tiltSeq);
    H.requestFrame();
  }

  function tiltSetState(st) {
    tiltState = st;
    if (st !== 2) tiltZero();
    tiltSeq++;
    tiltNotify();
  }

  function tiltAttach(gen) {
    const onOrient = (ev) => {
      if (gen !== tiltGen) return;
      tiltClearProbeTimer();
      const beta = ev && ev.beta != null ? Number(ev.beta) : Number.NaN;
      const gamma = ev && ev.gamma != null ? Number(ev.gamma) : Number.NaN;
      const alpha = ev && ev.alpha != null ? Number(ev.alpha) : Number.NaN;
      if (!Number.isFinite(beta) && !Number.isFinite(gamma) && !Number.isFinite(alpha)) {
        tiltTeardown();
        tiltSetState(4); // UNAVAILABLE (desktop browser null-sensor probe)
        return;
      }
      const now = typeof performance !== 'undefined' && typeof performance.now === 'function'
        ? performance.now()
        : Date.now();
      if (tiltLastMs >= 0 && now - tiltLastMs < 15) return;
      tiltLastMs = now;
      tiltPitch = Number.isFinite(beta) ? beta * TILT_DEG2RAD : 0;
      tiltRoll = Number.isFinite(gamma) ? gamma * TILT_DEG2RAD : 0;
      let a = Number.isFinite(alpha) ? alpha : 0;
      a = ((a % 360) + 360) % 360;
      if (a > 180) a -= 360;
      tiltYaw = a * TILT_DEG2RAD;
      tiltState = 2; // ACTIVE
      tiltSeq++;
      tiltNotify();
    };
    tiltListener = onOrient;
    window.addEventListener('deviceorientation', onOrient);
    if (typeof setTimeout === 'function') {
      tiltProbeTimer = setTimeout(() => {
        tiltProbeTimer = 0;
        if (gen !== tiltGen || tiltState !== 1) return;
        tiltTeardown();
        tiltSetState(4); // UNAVAILABLE (no sensor events delivered within probe window)
      }, 1000);
    }
  }

  H.tiltStart = () => {
    tiltGen++;
    const gen = tiltGen;
    tiltTeardown();
    tiltZero();
    const DOE = typeof DeviceOrientationEvent !== 'undefined'
      ? DeviceOrientationEvent
      : (typeof window !== 'undefined' ? window.DeviceOrientationEvent : null);
    const insecure = typeof window !== 'undefined' && window.isSecureContext === false;
    if (insecure || !DOE || typeof window === 'undefined' || typeof window.addEventListener !== 'function') {
      tiltState = 4; // UNAVAILABLE
      tiltSeq++;
      return 0;
    }
    tiltState = 1; // STARTING
    tiltSeq++;
    if (typeof DOE.requestPermission === 'function') {
      try {
        Promise.resolve(DOE.requestPermission()).then((res) => {
          if (gen !== tiltGen) return;
          if (res === 'granted') {
            tiltAttach(gen);
          } else {
            tiltSetState(3); // DENIED
          }
        }).catch(() => {
          if (gen !== tiltGen) return;
          tiltSetState(3); // DENIED
        });
      } catch (_) {
        tiltState = 3; // DENIED
        tiltSeq++;
        return 0;
      }
      return 1;
    }
    tiltAttach(gen);
    return 1;
  };

  H.tiltStop = () => {
    tiltGen++;
    tiltTeardown();
    tiltState = 0; // IDLE
    tiltZero();
    tiltSeq++;
  };

  H.tiltPoll = (out, maxLen) => {
    if (!out || maxLen < 5) return 0;
    out[0] = tiltState;
    out[1] = tiltSeq;
    out[2] = tiltPitch;
    out[3] = tiltRoll;
    out[4] = tiltYaw;
    return 5;
  };

  // ---- MIDI input (Web MIDI `navigator.requestMIDIAccess({ sysex: false })`) ----
  // The same contract as the native hosts' midi_buf.h: a bounded queue of complete 1..3 byte
  // messages (SysEx, undefined status bytes and malformed data dropped), drained by midiPoll as
  // [state, inputs_seq, dropped, n, (handle, packed, time) * n], one coalesced OUTSIDE_MIDI notice.
  const MIDI_CAP = 512;
  let midiGen = 0;
  let midiState = 0; // 0 IDLE, 1 ACTIVE, 2 UNAVAILABLE, 3 ERROR
  let midiSeq = 0;
  let midiDropped = 0;
  let midiAccess = null;
  let midiListJson = '[]';
  let midiNextHandle = 0;
  const midiHandles = new Map(); // handle -> { port, listener }
  let midiQueue = []; // flat [handle, packed, time, ...]
  let midiTellPending = false;

  function midiMsgLen(s) {
    if (s < 0x80 || s > 0xFF) return 0;
    if (s < 0xC0) return 3;
    if (s < 0xE0) return 2;
    if (s < 0xF0) return 3;
    if (s === 0xF1 || s === 0xF3) return 2;
    if (s === 0xF2) return 3;
    if (s === 0xF6 || s === 0xF8 || s === 0xFA || s === 0xFB || s === 0xFC || s === 0xFE || s === 0xFF) return 1;
    return 0;
  }

  function midiTell() {
    if (midiTellPending) return;
    midiTellPending = true;
    Promise.resolve().then(() => {
      midiTellPending = false;
      if (outside) outside(OUTSIDE_MIDI, midiState, midiSeq);
      H.requestFrame();
    });
  }

  function midiPorts() {
    const out = [];
    const inputs = midiAccess && midiAccess.inputs;
    if (!inputs || typeof inputs.forEach !== 'function') return out;
    inputs.forEach((port) => {
      if (port && port.state !== 'disconnected' && port.id != null && String(port.id) !== '') out.push(port);
    });
    return out;
  }

  function midiListNow() {
    return JSON.stringify(midiPorts().map((p) => ({ id: String(p.id), name: String(p.name || 'MIDI Input') })));
  }

  function midiTeardown() {
    midiHandles.forEach((h) => {
      try { h.port.removeEventListener('midimessage', h.listener); } catch (_) {}
    });
    const ports = new Set();
    midiHandles.forEach((h) => ports.add(h.port));
    ports.forEach((p) => {
      try { const r = p.close && p.close(); if (r && r.catch) r.catch(() => {}); } catch (_) {}
    });
    midiHandles.clear();
    if (midiAccess) {
      try { midiAccess.onstatechange = null; } catch (_) {}
    }
    midiAccess = null;
    midiListJson = '[]';
    midiQueue = [];
    midiDropped = 0;
  }

  function midiOnMessage(handle, gen, ev) {
    if (gen !== midiGen || midiState !== 1 || !midiHandles.has(handle)) return;
    const d = ev && ev.data;
    if (!d || d.length < 1 || d.length > 3) return;
    const len = midiMsgLen(d[0]);
    if (len === 0 || len !== d.length) return;
    for (let i = 1; i < len; i++) if (d[i] >= 0x80) return;
    if (midiQueue.length >= MIDI_CAP * 3) {
      midiDropped++;
      midiTell();
      return;
    }
    const packed = len * 0x1000000 + d[0] * 0x10000 + (len > 1 ? d[1] : 0) * 0x100 + (len > 2 ? d[2] : 0);
    const ts = ev && Number.isFinite(ev.timeStamp) && ev.timeStamp > 0 ? ev.timeStamp : H.now();
    midiQueue.push(handle, packed, ts);
    midiTell();
  }

  H.midiStart = () => {
    if (midiState === 1) return 1;
    midiGen++;
    const gen = midiGen;
    midiTeardown();
    const nav = typeof navigator !== 'undefined' ? navigator : null;
    const insecure = typeof window !== 'undefined' && window.isSecureContext === false;
    if (insecure || !nav || typeof nav.requestMIDIAccess !== 'function') {
      midiState = 2; // UNAVAILABLE
      midiSeq++;
      return 0;
    }
    let pending;
    try {
      pending = nav.requestMIDIAccess({ sysex: false });
    } catch (_) {
      midiState = 3; // ERROR
      midiSeq++;
      return 0;
    }
    // Active at once; the inputs arrive (or the request fails) with a later notice.
    midiState = 1;
    midiSeq++;
    Promise.resolve(pending).then((acc) => {
      if (gen !== midiGen) return;
      midiAccess = acc;
      try {
        acc.onstatechange = () => {
          if (gen !== midiGen || midiState !== 1) return;
          const now = midiListNow();
          if (now === midiListJson) return; // our own open/close, or outputs
          midiListJson = now;
          midiSeq++;
          midiTell();
        };
      } catch (_) {}
      midiListJson = midiListNow();
      midiSeq++;
      midiTell();
    }, (err) => {
      if (gen !== midiGen) return;
      midiState = err && err.name === 'NotSupportedError' ? 2 : 3;
      midiSeq++;
      midiTell();
    });
    return 1;
  };

  H.midiStop = () => {
    midiGen++;
    midiTeardown();
    midiState = 0; // IDLE
    midiSeq++;
  };

  H.midiInputs = () => (midiState === 1 && midiAccess ? midiListNow() : '[]');

  H.midiOpen = (id) => {
    if (midiState !== 1 || !midiAccess) return 0;
    const port = midiPorts().find((p) => String(p.id) === String(id));
    if (!port) return 0;
    midiNextHandle = midiNextHandle >= 0x7FFFFFFE ? 1 : midiNextHandle + 1;
    const handle = midiNextHandle;
    const gen = midiGen;
    const listener = (ev) => midiOnMessage(handle, gen, ev);
    try {
      port.addEventListener('midimessage', listener);
      const r = port.open && port.open();
      if (r && r.catch) r.catch(() => {});
    } catch (_) {
      return 0;
    }
    midiHandles.set(handle, { port, listener });
    return handle;
  };

  H.midiClose = (handle) => {
    const h = midiHandles.get(handle);
    if (!h) return;
    midiHandles.delete(handle);
    try { h.port.removeEventListener('midimessage', h.listener); } catch (_) {}
    let shared = false;
    midiHandles.forEach((o) => { if (o.port === h.port) shared = true; });
    if (!shared) {
      try { const r = h.port.close && h.port.close(); if (r && r.catch) r.catch(() => {}); } catch (_) {}
    }
    const kept = [];
    for (let i = 0; i < midiQueue.length; i += 3) {
      if (midiQueue[i] !== handle) kept.push(midiQueue[i], midiQueue[i + 1], midiQueue[i + 2]);
    }
    midiQueue = kept;
  };

  H.midiPoll = (out, maxLen) => {
    if (!out || maxLen < 4) return 0;
    const room = Math.floor((maxLen - 4) / 3);
    const n = Math.min(room, midiQueue.length / 3);
    out[0] = midiState;
    out[1] = midiSeq;
    out[2] = midiDropped;
    out[3] = n;
    midiDropped = 0;
    for (let i = 0; i < n * 3; i++) out[4 + i] = midiQueue[i];
    midiQueue = midiQueue.slice(n * 3);
    return 4 + n * 3;
  };

  function invokeFirstPresented(fn) {
    try {
      fn();
    } catch (err) {
      try { console.error(err); } catch (_) {}
    }
  }

  function fireFirstPresented() {
    const legacy = onFirstPresented;
    onFirstPresented = null;
    if (legacy) invokeFirstPresented(legacy);
    if (onFirstPresentedListeners.size > 0) {
      const list = Array.from(onFirstPresentedListeners);
      onFirstPresentedListeners.clear();
      for (const entry of list) invokeFirstPresented(entry.fn);
    }
    scheduleIdlePrewarm();
  }

  function finishPresent() {
    if (renderBackend.isLost()) return false;
    lastPresentAt = typeof performance !== 'undefined' && performance.now ? performance.now() : 0;
    if (!presentedOnce) {
      presentedOnce = true;
      if (winActive === 0) {
        mainPresentedOnce = true;
        bootStageCb = null;
        fireFirstPresented();
      }
    }
    return true;
  }

  let bootStageCb = null;
  function reportBootStage(stage, ready = -1, total = 0) {
    if (!bootStageCb || winActive !== 0 || presentedOnce) return;
    try { bootStageCb(stage, ready, total); } catch {}
  }

  const BOOT_STAGE_ORDER = {
    runtime: 0,
    fetch: 1,
    compile: 2,
    font: 3,
    start: 4,
    graphics: 5,
    firstFrame: 6,
    shaders: 7,
    draw: 8,
    ready: 9,
  };
  const BOOT_STAGE_TEXT = {
    runtime: 'Loading runtime…',
    fetch: 'Loading app…',
    compile: 'Loading & compiling app…',
    font: 'Loading font…',
    start: 'Starting app…',
    graphics: 'Preparing graphics…',
    firstFrame: 'Preparing first frame…',
    shaders: 'Compiling shaders…',
    draw: 'Drawing first frame…',
  };
  const BOOT_STAGE_PCT = {
    runtime: null,
    fetch: 0.12,
    compile: 0.28,
    font: 0.42,
    start: 0.48,
    graphics: 0.56,
    firstFrame: 0.62,
    shaders: 0.65,
    draw: 0.95,
    ready: 1,
  };

  H.setBootStage = (fn) => {
    bootStageCb = typeof fn === 'function' ? fn : null;
  };
  H.bootTracker = ({ bp, bs, bt, cfg } = {}) => {
    const rawLoad = typeof cfg?.loading === 'string' ? cfg.loading.trim() : '';
    const rawStart = typeof cfg?.starting === 'string' ? cfg.starting.trim() : '';
    const customLoad = rawLoad !== '' && rawLoad !== BOOT_STAGE_TEXT.runtime;
    const customStart = rawStart !== '' && rawStart !== BOOT_STAGE_TEXT.start;
    let done = false;
    let errStopped = false;
    let maxOrder = -1;
    let maxPct = -1;
    let maxShaderReady = -1;
    let lastShaderTotal = 0;
    let lastText = (bs && bs.textContent) || (customLoad ? rawLoad : BOOT_STAGE_TEXT.runtime);
    let lastPc = undefined;
    let lastRun = undefined;
    if (bt && lastText) bt.setAttribute('aria-valuetext', lastText);

    const step = (stage, ready = -1, total = 0) => {
      if (done || (errStopped && stage !== 'ready')) return;
      const order = BOOT_STAGE_ORDER[stage];
      if (order === undefined || order < maxOrder) return;
      let pct = BOOT_STAGE_PCT[stage];
      let text = '';
      if (stage === 'shaders' && ready >= 0 && total > 0) {
        if (total !== lastShaderTotal) {
          lastShaderTotal = total;
          maxShaderReady = -1;
        } else if (order === maxOrder && ready < maxShaderReady) {
          return;
        }
        const clamped = Math.min(ready, total);
        maxShaderReady = Math.max(maxShaderReady, clamped);
        pct = 0.65 + (clamped / total) * 0.29;
        text = customStart ? rawStart : `Compiling shaders · ${clamped}/${total}`;
      } else if (stage !== 'ready') {
        text = order <= 3
          ? (customLoad ? rawLoad : BOOT_STAGE_TEXT[stage])
          : (customStart ? rawStart : BOOT_STAGE_TEXT[stage]);
      }
      const run = stage !== 'ready' && pct != null;
      let pc = pct == null ? null : Math.max(0, Math.min(100, Math.round(pct * 100)));
      if (pc !== null) {
        if (stage !== 'ready' && pc >= 100) pc = 99;
        if (pc < maxPct) pc = maxPct;
        maxPct = pc;
      }
      maxOrder = order;
      if (bp) {
        if (pc === null) {
          if (lastPc !== null) {
            bp.className = 'ind';
            bp.style.width = '';
            bt?.removeAttribute('aria-valuenow');
            lastPc = null;
            lastRun = null;
          }
        } else if (pc !== lastPc || run !== lastRun) {
          bp.className = run ? 'run' : '';
          bp.style.width = pc + '%';
          bt?.setAttribute('aria-valuenow', '' + pc);
          lastPc = pc;
          lastRun = run;
        }
      }
      if (text && text !== lastText) {
        if (bs) bs.textContent = text;
        bt?.setAttribute('aria-valuetext', text);
        lastText = text;
      }
      if (stage === 'ready') {
        done = true;
        if (bootStageCb === step) bootStageCb = null;
      }
    };
    const stop = () => {
      errStopped = true;
      if (bootStageCb === step) bootStageCb = null;
    };
    H.setBootStage(step);
    return { step, stop };
  };

  H.isShaderWaiting = () => !stopped && (shaderWaitRaf !== 0
    || (activeBackendKind === 'pending' && wantsWebGPU())
    || (activeBackendKind === 'webgpu' && (!mainPresentedOnce || wgpuFramePipelinesPending > 0
      || wgpuState?.glassAwaited?.())));
  H.setOnFirstPresented = (fn) => {
    if (mainPresentedOnce) { if (typeof fn === 'function') invokeFirstPresented(fn); }
    else onFirstPresented = typeof fn === 'function' ? fn : null;
  };
  H.addOnFirstPresented = (fn) => {
    if (typeof fn !== 'function') return () => {};
    if (mainPresentedOnce) {
      invokeFirstPresented(fn);
      return () => {};
    }
    const entry = { fn };
    onFirstPresentedListeners.add(entry);
    return () => { onFirstPresentedListeners.delete(entry); };
  };

  function idlePrewarmAborted() {
    return idlePrewarmCancelled || stopped || shotAt >= 0
      || (typeof window !== 'undefined' && (window.__done !== undefined || window.__shot !== undefined));
  }
  function clearIdlePrewarmHandle() {
    idlePrewarmDeferred = false;
    if (idlePrewarmHandle) {
      const id = idlePrewarmHandle;
      const isIdle = idlePrewarmIsIdle;
      idlePrewarmHandle = 0;
      idlePrewarmIsIdle = false;
      try {
        if (isIdle && typeof cancelIdleCallback === 'function') cancelIdleCallback(id);
        else if (typeof clearTimeout === 'function') clearTimeout(id);
      } catch {}
    }
    if (idlePrewarmVisible) {
      try { document.removeEventListener('visibilitychange', idlePrewarmVisible); } catch {}
      idlePrewarmVisible = null;
    }
  }
  function clearIdlePrewarmWaitTimer() {
    if (idlePrewarmWaitTimer) {
      const id = idlePrewarmWaitTimer;
      idlePrewarmWaitTimer = 0;
      try { if (typeof clearTimeout === 'function') clearTimeout(id); } catch {}
    }
  }
  function armIdlePrewarmWaitTimer() {
    if (idlePrewarmWaitTimer || typeof setTimeout !== 'function') return;
    idlePrewarmWaitTimer = setTimeout(() => {
      idlePrewarmWaitTimer = 0;
      if (!idlePrewarmWaitAhead) return;
      idlePrewarmWaitAhead = false;
      idlePrewarmPhase = 3;
      idlePrewarmCb = null;
      clearIdlePrewarmHandle();
    }, IDLE_PREWARM_AHEAD_WAIT_MAX_MS);
  }
  function stopIdlePrewarm() {
    idlePrewarmCancelled = true;
    idlePrewarmPhase = 3;
    idlePrewarmCb = null;
    idlePrewarmWaitAhead = false;
    clearIdlePrewarmWaitTimer();
    clearIdlePrewarmHandle();
  }
  function resumeIdlePrewarmAfterAhead() {
    if (idlePrewarmWaitAhead && aheadQueue.size === 0 && aheadSent.size === 0) {
      idlePrewarmWaitAhead = false;
      clearIdlePrewarmWaitTimer();
      scheduleIdlePrewarm();
    }
  }
  function idlePrewarmWhenVisible() {
    if (idlePrewarmVisible || typeof document === 'undefined' || typeof document.addEventListener !== 'function') return;
    idlePrewarmVisible = () => {
      if (document.hidden) return;
      try { document.removeEventListener('visibilitychange', idlePrewarmVisible); } catch {}
      idlePrewarmVisible = null;
      scheduleIdlePrewarm();
    };
    document.addEventListener('visibilitychange', idlePrewarmVisible);
  }
  function anyWindowBusyForIdle(ignoreWinActive = false) {
    if (inFrame || pending || (!ignoreWinActive && winActive !== 0) || activePointers.size > 0
        || shaderWaitRaf || shaderDeferred || (prewarmInFlight && !hasParallelExt())) return true;
    if (!winsOpen) return false;
    for (let i = 0; i < MB_WINS; i++) {
      const s = wins[i];
      if (i === winActive || !s || s.closed) continue;
      if ((s.activePointers && s.activePointers.size > 0) || s.shaderWaitRaf || s.shaderDeferred
          || (s.prewarmInFlight && !isParallelExt(s.extParallel))) return true;
    }
    return false;
  }
  function resumeDeferredIdlePrewarm(ignoreWinActive = false) {
    if (idlePrewarmDeferred && !anyWindowBusyForIdle(ignoreWinActive)) {
      idlePrewarmDeferred = false;
      scheduleIdlePrewarm();
    }
  }
  function idlePrewarmBusy(deadline) {
    if (anyWindowBusyForIdle(false)) return true;
    if (deadline && typeof deadline.timeRemaining === 'function' && deadline.timeRemaining() < 4) return true;
    return false;
  }
  function prewarmScrollJsHelpers() {
    const scratch = new Float32Array(INST * 2);
    // Instance 0: plain rect (kind 0), unclipped, tid 0.
    scratch[2] = 8; scratch[3] = 8; scratch[11] = 1;
    scratch[16] = 0; scratch[17] = 0; scratch[18] = 16; scratch[19] = 16;
    // Instance 1: group header (kind 13) referencing nonexistent group id -1.
    const g1 = INST;
    scratch[g1 + 5] = 13;
    scratch[g1 + 12] = -1;
    scratch[g1 + 14] = 1;
    const savedF32 = f32;
    const savedCutOn = cutOn;
    const savedExpanded = expanded;
    const savedWritten = written;
    const savedLensLeft = lensLeft;
    const savedCaptureKeys = captureKeys.size > 0 ? Array.from(captureKeys.entries()) : null;
    const savedDonorOfBuf = donorOfBuf;
    const savedDonorDelegatedCount = donorDelegatedCount;
    const savedDonorEligTids = donorEligTids.size > 0 ? Array.from(donorEligTids) : null;
    try {
      f32 = scratch;
      expanded = new Float32Array(INST * 2);
      donorOfBuf = new Int32Array(2);
      expandGroups(scratch, 2);
      trimStripParts([[0, 0, 10, 100], [0, 20, 100, 80]]);
      closeGlassParts([[0, 0, 8, 8], [20, 0, 8, 8]], 1, null, null);
      frameBoxes({ n: 1, box: new Float64Array(4), boxed: false });
      computeDonorPlan(1, 16, 16, 1);
    } finally {
      f32 = savedF32;
      cutOn = savedCutOn;
      expanded = savedExpanded;
      written = savedWritten;
      lensLeft = savedLensLeft;
      captureKeys.clear();
      if (savedCaptureKeys) {
        for (let i = 0; i < savedCaptureKeys.length; i++) captureKeys.set(savedCaptureKeys[i][0], savedCaptureKeys[i][1]);
      }
      donorOfBuf = savedDonorOfBuf;
      donorDelegatedCount = savedDonorDelegatedCount;
      donorEligTids.clear();
      if (savedDonorEligTids) {
        for (let i = 0; i < savedDonorEligTids.length; i++) donorEligTids.add(savedDonorEligTids[i]);
      }
    }
  }
  function scheduleIdlePrewarm() {
    if (!mainPresentedOnce || idlePrewarmHandle || idlePrewarmVisible || idlePrewarmPhase >= 3) return;
    if (idlePrewarmAborted()) { stopIdlePrewarm(); return; }
    if (typeof requestIdleCallback === 'function') {
      idlePrewarmIsIdle = true;
      idlePrewarmHandle = requestIdleCallback(runIdlePrewarmSlice);
    } else if (typeof setTimeout === 'function') {
      idlePrewarmIsIdle = false;
      idlePrewarmHandle = setTimeout(runIdlePrewarmSlice, 16);
    }
  }
  function runIdlePrewarmSlice(deadline) {
    idlePrewarmHandle = 0;
    idlePrewarmIsIdle = false;
    if (idlePrewarmAborted()) { stopIdlePrewarm(); return; }
    if (typeof document !== 'undefined' && document.hidden) {
      idlePrewarmWhenVisible();
      return;
    }
    if (idlePrewarmBusy(deadline)) {
      if (typeof requestIdleCallback === 'function') scheduleIdlePrewarm();
      else idlePrewarmDeferred = true;
      return;
    }
    if (idlePrewarmPhase === 0) {
      idlePrewarmPhase = 1;
      if (activeBackendKind === 'webgl2' && gl && !gl.isContextLost() && cv && !cv2
          && canvas && canvas.width > 0 && canvas.height > 0 && canPrewarm()) {
        try {
          ensureCanvas2();
        } finally {
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          gl.bindTexture(gl.TEXTURE_2D, null);
        }
      }
      scheduleIdlePrewarm();
      return;
    }
    if (idlePrewarmPhase === 1) {
      idlePrewarmPhase = 2;
      prewarmScrollJsHelpers();
      if (idlePrewarmCb) scheduleIdlePrewarm();
      else idlePrewarmPhase = 3;
      return;
    }
    if (idlePrewarmPhase === 2) {
      const cbFn = idlePrewarmCb;
      if (!cbFn) { idlePrewarmPhase = 3; return; }
      const isUploadStep = idlePrewarmWasmStep >= 7;
      if (isUploadStep) {
        if (aheadQueue.size > 0 || aheadSent.size > 0) {
          idlePrewarmWaitAhead = true;
          armIdlePrewarmWaitTimer();
          return;
        }
        if (aheadCache.size === 0) {
          idlePrewarmPhase = 3;
          idlePrewarmCb = null;
          return;
        }
      }
      let more = 0;
      if (isUploadStep) idleGlyphCacheOnly = true;
      try {
        more = cbFn(idlePrewarmWasmStep++);
      } catch {
        more = 0;
      } finally {
        if (isUploadStep) {
          idleGlyphCacheOnly = false;
          if (activeBackendKind === 'webgl2' && gl && !gl.isContextLost()) {
            gl.bindTexture(gl.TEXTURE_2D, null);
          }
        }
      }
      if (more && !idlePrewarmAborted()) scheduleIdlePrewarm();
      else {
        idlePrewarmPhase = 3;
        idlePrewarmCb = null;
      }
    }
  }
  H.setIdlePrewarm = (fn) => {
    idlePrewarmWaitAhead = false;
    clearIdlePrewarmWaitTimer();
    clearIdlePrewarmHandle();
    idlePrewarmWasmStep = 0;
    idlePrewarmCb = typeof fn === 'function' ? fn : null;
    if (idlePrewarmCb && !idlePrewarmAborted() && idlePrewarmPhase >= 3) {
      idlePrewarmPhase = 2;
    } else if (!idlePrewarmCb && idlePrewarmPhase === 2) {
      idlePrewarmPhase = 3;
    }
    if (idlePrewarmCb && mainPresentedOnce) scheduleIdlePrewarm();
  };

  // The frame last presented (in f32) drawn: whole, or where it was told changed (H.renderDirty) into cv and that shown.
  // `fromCache`: drawn again as it was, for adaptive glass easing (scheduleAdRaf) or async shader readiness
  // (scheduleShaderWait): f32 and what the GPU holds of it (frameUpload) as they are, nothing copied or uploaded again.
  // Returns true if the frame was drawn, or false if deferred waiting for off-thread shader compilation.
  function presentCached(fromCache = false) {
    if (fromCache && !lastKept) return false;
    return withVideoPictures(lastN, () => drawCached(fromCache));
  }
  function drawCached(fromCache) {
    const n = lastN, r = lastR, g = lastG, b = lastB;
    if (winActive === 0 && coldDraws === undefined && n > 0 && refFrameName === null) {
      coldDraws = detectColdDraws();
    }
    let cold = winActive === 0 && coldDraws, fenceFailed = false;
    if (cold) {
      if (gl.isContextLost()) {
        endColdTurn(cold);
        return false;
      }
      if (!canAsyncShaders() || typeof requestAnimationFrame !== 'function') {
        endColdTurn(cold);
        // A synchronous capture replaces this frame, not the renderer choice.
        if (cold.fence?.draw) {
          releaseFence(cold.fence, true);
          cold.fence = null;
        }
        cold.baseline = false;
        cold = null;
      } else if (coldPaused()) {
        endColdTurn(cold);
        shaderDeferred = dirtyWhole = true;
        return false;
      } else if (cold.fence) {
        // Poll before starting any links for a replacement frame.
        const live = cold.fence.sync;
        if (!fenceReady(cold.fence)) {
          // After one timeout, advance one unsignaled fence per rAF until
          // the driver really signals again. Replacement frames must wait.
          if (!fromCache || (!cold.overdue && performance.now() - cold.started < SHADER_WAIT_FENCE_MAX_MS)) {
            return deferShaderFrame();
          }
          cold.overdue = true;
          releaseFence(cold.fence, false);
        } else if (live && !cold.fence.failed) {
          cold.overdue = false;
        }
        if (cold.fence.draw) endColdTurn(cold);
        if (cold.fence.failed) {
          // Drain even the unstarted links synchronously. A fresh fence here
          // could stall the same frame for a second full timeout.
          fenceFailed = true;
          cold = coldDraws = null;
        } else {
          if (cold.fence.draw && !cold.fence.vertexOnly) cold.baseline = true;
          cold.fence = null;
        }
      }
    }
    adMode = 1;
    adCurDt = adNextDt();
    adSameAgain = (fromCache || adToldSame) && adStreamsSeen === streamShows;
    adToldSame = false;
    adStreamsSeen = streamShows;
    // A deferred frame keeps its assigned bare-ink slots and serial through
    // link batches and private draws. A replacement frame needs a fresh scan.
    if (!cold || !shaderDeferred || startNeededGen !== f32Gen || startNeededScale !== dpr) {
      adFrameSerial++;
      veilAssign(n, adFrameSerial);
    }
    const pendingProgsForFrame = startNeeded(n, dpr, !!cold);
    if (cold && gl.isContextLost()) {
      endColdTurn(cold);
      return false;
    }
    if (cold?.turn && !pendingProgsForFrame.includes(cold.turn.pend)) endColdTurn(cold);
    const reportMainBoot = winActive === 0 && !presentedOnce && bootStageCb !== null;
    if (n > 0 && pendingProgsForFrame.length > 0 && !fenceFailed && canAsyncShaders() && !(gl.isContextLost && gl.isContextLost())) {
      const hasRaf = winActive === 0
        ? typeof requestAnimationFrame === 'function'
        : !!(wins[winActive] && !wins[winActive].closed && typeof wins[winActive].win.requestAnimationFrame === 'function');
      if (hasRaf) {
        attachFence(pendingProgsForFrame);
        const now = typeof performance !== 'undefined' && performance.now ? performance.now() : 0;
        let readyCount = 0, waiting;
        for (let i = 0; i < pendingProgsForFrame.length; i++) {
          const p = pendingProgsForFrame[i];
          // A newly attached link can signal on its first poll. A fence
          // already released at the deadline is not evidence of recovery.
          const live = cold && cold.overdue && !p.done && p.fence?.sync;
          if (isPendReady(p)) {
            readyCount++;
            if (live && !p.fence.failed) cold.overdue = false;
          } else waiting = p;
        }
        if (cold) {
          // Hold the shared link fence even if a new frame replaces this
          // scan. Only a completed draw fence establishes a canvas baseline.
          if (pendingProgsForFrame.some(p => p.fence?.failed)) {
            endColdTurn(cold);
            cold = coldDraws = null;
          } else if (waiting) {
            endColdTurn(cold);
            cold.fence = waiting.fence;
            cold.started = now;
            if (reportMainBoot) reportBootStage('shaders', -1, pendingProgsForFrame.length);
            return deferShaderFrame();
          } else if (startColdDraw(pendingProgsForFrame, cold)) {
            return deferShaderFrame();
          }
          if (gl.isContextLost()) return false;
          cold = coldDraws;
          // The all-kinds fallback has no private draw. Yield after its link,
          // but drain the frame immediately if the optional draw failed.
          if (cold && pendingProgsForFrame.links) return deferShaderFrame();
        } else if (readyCount < pendingProgsForFrame.length) {
          if (reportMainBoot) {
            reportBootStage('shaders', hasParallelExt() ? readyCount : -1, pendingProgsForFrame.length);
          }
          if (!shaderWaitStart || readyCount > shaderWaitReadyCount) {
            shaderWaitStart = now || Number.MIN_VALUE; // zero is also a valid first timestamp
            shaderWaitReadyCount = readyCount;
          }
          if (winActive === 0 && coldPaused()) shaderWaitHidden = true;
          const waitLimit = hasParallelExt() ? SHADER_WAIT_MAX_MS : SHADER_WAIT_FENCE_MAX_MS;
          const timedOut = shaderWaitStart > 0 && now > shaderWaitStart && (now - shaderWaitStart >= waitLimit);
          if (!timedOut) return deferShaderFrame();
        } else if (reportMainBoot && hasParallelExt()) {
          reportBootStage('shaders', readyCount, pendingProgsForFrame.length);
        }
        // A renderer that hides its name (or one not listed) but took a full visible wait to link this frame's
        // programs pays like a software one: draw this frame as linked, then pace and isolate later first uses.
        if (!cold && winActive === 0 && coldDraws === null && !fenceFailed && shaderWaitStart > 0 &&
            !shaderWaitHidden && !coldPaused() && readyCount === pendingProgsForFrame.length && canColdDraws() &&
            !pendingProgsForFrame.some(p => p.fence?.failed) &&
            now > shaderWaitStart && now - shaderWaitStart >= COLD_DRAW_SLOW_FENCE_MS) {
          coldDraws = makeColdDraws();
        }
      }
    }
    cancelShaderWait();
    shaderWaitStart = 0;
    shaderWaitReadyCount = 0;
    shaderWaitHidden = false;
    // A failed fence must fall back with the entire frame, including links
    // that had not yet been submitted.
    if (pendingProgsForFrame.links) startFrameBatch(pendingProgsForFrame, false);
    adoptPending(pendingProgsForFrame);
    if (reportMainBoot) reportBootStage('draw');
    computeDonorPlan(n, canvas.width / dpr, canvas.height / dpr, dpr);
    donorPlanReady = true;
    let doShift = shiftHas;
    shiftHas = false;
    const whole = !dirtyTold || dirtyWhole || missing || shaderDeferred;
    shaderDeferred = false;
    if (whole) doShift = false;
    const shiftWarm = doShift && !cvOk && !shiftStretched();
    if (doShift && !shiftWarm && (!cvOk || !cv || cv.w !== canvas.width || cv.h !== canvas.height || shiftStretched())) {
      doShift = false;
      dirtyWhole = true;
    }
    const adaptiveDamage = !whole && !dirtyWhole && adSettling;
    const settleStart = dirty.length;
    const settleBoxes = adaptiveDamage ? [] : null;
    if (adaptiveDamage) {
      for (let i = 0; i < AD_MAX; i++) {
        const s = adSlots[i];
        if (s.active && s.settleLeft > 0) dirty.push([s.cx - s.hx - 4, s.cy - s.hy - 4, s.hx * 2 + 8, s.hy * 2 + 8]);
      }
      // (bare adaptive words easing: their own box)
      for (const v of veil.slots) {
        if (v.who !== 0 && v.settleLeft > 0) dirty.push([v.cx - v.hx - 2, v.cy - v.hy - 2, v.hx * 2 + 4, v.hy * 2 + 4]);
      }
    }
    // Switching back to the default framebuffer can compile the same pipeline
    // again. Keep interactive whole frames on RGBA8 even after resize or trim.
    if (cold && cold.baseline) {
      cold.baseline = false;
      cold.used = true;
      dirtyWhole = true;
    }
    const wholeNow = whole || dirtyWhole;
    // Once cv already exists at the canvas size, keep whole frames on cv so cvOk stays valid
    // instead of forcing an immediate second whole-frame redraw on the next partial frame.
    const keepCv = !!(cv && cv.w === canvas.width && cv.h === canvas.height && !gl.isContextLost() &&
      refFrameName === null && !rendering && shotAt < 0);
    const coldReuse = !!(wholeNow && cold && cold.used && !gl.isContextLost());
    const reuse = coldReuse || (wholeNow && keepCv) || shiftWarm;
    if (!wholeNow || reuse) ensureCanvas(coldReuse);
    if (!cv || (wholeNow && !reuse)) {
      dirtyTold = false;
      dirtyWhole = false;
      dirty = [];
      cvOk = false;
      target = null;
      frameUpload(n);
      glassDrawn = false;
      drawFrame(n, r, g, b, false, 1, canvas.width, canvas.height, dpr, true);
      donorPlanReady = false;
      missing = drewMissing;
      adFinalizeFrame(true, adFrameSerial);
      glassIdleTick();
      return finishPresent();
    }
    let parts = takeParts(!wholeNow && cvOk, settleBoxes, settleStart);
    let ride = null, direct = false;
    if (parts && (doShift || cv.ride)) {
      ride = rideNext(cv.ride, doShift, parts);
      parts = ride && ride.parts;
    }
    cv.ride = null;
    damagePinnedSlots.clear();
    damageHits.clear();
    damageBounds.clear();
    curW = canvas.width; curH = canvas.height; curScale = dpr;
    if (parts) closeGlassParts(parts, n, n > 0 ? donorOfBuf : null,
      [curW, curH, dpr, r, g, b], damageBounds, settleBoxes);
    let shifted = false;
    if (ride) {
      direct = doShift && !(cold && cold.used) && rideShown(ride, parts);
      if (direct) {
        // (cleared first, as below)
        gl.disable(gl.SCISSOR_TEST);
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
      } else ensureCanvas2();
      shifted = (direct || !!cv2) && canvasShiftBlit(cv.fb, direct ? null : cv2.fb, parts, ride);
      direct = direct && shifted;
    }
    target = direct ? null : shifted ? cv2.fb : cv.fb;
    const kept = shifted || !ride;
    // the frame's instances and its shapes' pieces uploaded once, whether drawn whole or a part at a time (each part
    // uploaded them all again: a list scrolled spent a fifth of its frames in bufferData)
    frameUpload(n);
    glassDrawn = false;
    if (!parts || !kept) {
      drawFrame(n, r, g, b, false, 1, canvas.width, canvas.height, dpr, true);
      missing = drewMissing;
    } else if (parts.length) {
      let any = false;
      for (const p of parts) {
        for (let i = 0; i < 4; i++) cut[i] = p[i];
        drawFrame(n, r, g, b, true, 1, canvas.width, canvas.height, dpr, true);
        any = any || drewMissing;
      }
      missing = any;
    }
    if (direct) cv.ride = ride;
    else if (shifted) {
      const tmp = cv;
      cv = cv2;
      cv2 = tmp;
    }
    donorPlanReady = false;
    damagePinnedSlots.clear();
    damageHits.clear();
    damageBounds.clear();
    adFinalizeFrame(!parts || !kept, adFrameSerial);
    glassIdleTick();
    cvOk = !missing;
    target = null;
    if (direct) {
      gl.disable(gl.SCISSOR_TEST);
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      return finishPresent();
    }
    gl.disable(gl.SCISSOR_TEST);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, cv.fb);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, null);
    // (cleared first: a drawing buffer shown is cleared as it is next drawn to, and Chromium does not count a blit
    // as that: a frame that drew nothing new, only the blit, read back as cleared)
    gl.clearColor(0, 0, 0, 0);
    gl.clear(gl.COLOR_BUFFER_BIT);
    gl.blitFramebuffer(0, 0, cv.w, cv.h, 0, 0, cv.w, cv.h, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    return finishPresent();
  }

  // A frame presented: whole frames normally straight onto the default framebuffer (null); once the app reports partial
  // dirty rects, into cv (building a baseline if !cvOk, then scissor-updating dirty rects) and blitted onto null.
  function webglPresent(buf, n, r, g, b) {
    // (told unchanged while adaptive glass eases: drawn, but the same again as one settling draws, presentCached)
    adToldSame = toldUnchanged();
    if (presentQuiet()) {
      adToldSame = false;
      // (the frame counted still: its clock for adaptive glass's easing, and glass not drawn for GLASS_IDLE frames let
      // go of, as a frame drawn with no part did)
      adNextDt();
      glassIdleTick();
      schedulePrewarm();
      return 'quiet';
    }
    const len = n * INST;
    // (and the frame's ground after it: a rect over all the window, opaque, a part drawn again first)
    if (f32.length < len + INST) f32 = new Float32Array(len * 2 + INST);
    if (typeof buf.subarray === 'function') f32.set(buf.subarray(0, len), 0);
    else for (let i = 0; i < len; i++) f32[i] = buf[i];
    flipLayerUVs(f32, n);
    f32.fill(0, len, len + INST);
    f32[len] = -16; f32[len + 1] = -16; f32[len + 2] = cssW + 32; f32[len + 3] = cssH + 32;
    f32[len + 8] = r; f32[len + 9] = g; f32[len + 10] = b; f32[len + 11] = 1;
    f32[len + 16] = -1e9; f32[len + 17] = -1e9; f32[len + 18] = 1e9; f32[len + 19] = 1e9;
    // (another frame in f32: what was worked out of the last (frameIndex) and uploaded of it (frameUpload) is not this)
    f32Gen++;
    uploadedFor = -1;
    lastN = n; lastR = r; lastG = g; lastB = b; lastKept = true;
    if (presentCached(false)) {
      schedulePrewarm();
      return 'presented';
    }
    return 'deferred';
  }
  function writeRefFrameDataUrl(name, res) {
    if (!name || !res) return;
    const c2 = document.createElement('canvas');
    c2.width = res.w;
    c2.height = res.h;
    const x2 = c2.getContext('2d');
    if (!x2) return;
    const img = x2.createImageData(res.w, res.h);
    img.data.set(res.px);
    x2.putImageData(img, 0, 0);
    if (!window.__mbref) window.__mbref = {};
    window.__mbref[name] = c2.toDataURL('image/png');
  }
  function captureRefFrameNamed(name) {
    if (!name) return;
    if (renderBackend.kind === 'webgpu' && typeof renderBackend.readCanvasRgbaAsync === 'function') {
      const gen = deviceGen;
      const wid = winActive;
      renderBackend.readCanvasRgbaAsync().then((res) => {
        if (!res || deviceGen !== gen || stopped) return;
        if (wid !== 0 && (!wins[wid] || wins[wid].closed)) return;
        writeRefFrameDataUrl(name, res);
      }).catch(() => {});
      return;
    }
    writeRefFrameDataUrl(name, renderBackend.readCanvasRgba());
  }
  function captureRefFrame() {
    if (refFrameName === null) return;
    const name = refFrameName;
    refFrameName = null;
    captureRefFrameNamed(name);
  }
  // Group ids are reserved across windows by view_ride until group_drop (which
  // may arrive in another window). Only the owning window can draw a group.
  const groups = new Map();
  let expanded = new Float32Array(0), written = 0, lensLeft = 0;
  const groupDepth = 8;
  const headers = new Float32Array(20 * groupDepth);

  // Native groups.h: an unrotated quad with no side effects may be discarded.
  function groupGrow(a, b) {
    if (a[b + 32] !== 0 || a[b + 20] !== 0 || a[b + 23] !== 0 ||
        a[b + 53] !== 0 || a[b + 55] !== 0 || a[b + 57] !== 0 || a[b + 59] !== 0) return -1;
    switch (Math.trunc(Math.fround(a[b + 5] + 0.5))) {
      case 0: return a[b + 21] !== 0 || a[b + 22] !== 0 ? -1 : 1;
      case 16: return 1;
      case 1: case 3: case 10: case 11: return 0;
      case 2: return Math.abs(a[b + 7]) * 3 + 2;
      default: return -1;
    }
  }

  function groupOutside(a, b, grow) {
    const c0 = a[b + 16], c1 = a[b + 17], c2 = a[b + 18], c3 = a[b + 19];
    if (c2 < c0 || c3 < c1) return true;
    const x = a[b], y = a[b + 1], w = a[b + 2], h = a[b + 3];
    const xw = x + w, yh = y + h;
    let x0 = Math.max(Math.min(x, xw) - grow, c0 - 2);
    let y0 = Math.max(Math.min(y, yh) - grow, c1 - 2);
    let x1 = Math.min(Math.max(x, xw) + grow, Math.max(c0, c2) + 2);
    let y1 = Math.min(Math.max(y, yh) + grow, Math.max(c1, c3) + 2);
    if (x1 < x0 || y1 < y0) return true;
    if (a[b + 24] > 0 || a[b + 25] > 0 || a[b + 26] > 0 || a[b + 27] > 0) {
      const p0 = a[b + 60], p1 = a[b + 61], p2 = a[b + 62], p3 = a[b + 63];
      x0 = Math.max(x0, p0 - 2); y0 = Math.max(y0, p1 - 2);
      x1 = Math.min(x1, Math.max(p0, p2) + 2);
      y1 = Math.min(y1, Math.max(p1, p3) + 2);
      if (x1 < x0 || y1 < y0) return true;
    }
    if (a[b + 44] > 0 || a[b + 45] > 0 || a[b + 46] > 0 || a[b + 47] > 0) {
      const p0 = a[b + 40], p1 = a[b + 41], p2 = a[b + 42], p3 = a[b + 43];
      x0 = Math.max(x0, p0 - 2); y0 = Math.max(y0, p1 - 2);
      x1 = Math.min(x1, Math.max(p0, p2) + 2);
      y1 = Math.min(y1, Math.max(p1, p3) + 2);
      if (x1 < x0 || y1 < y0) return true;
    }
    return false;
  }

  function groupCalcBounds(g) {
    if (g.heads) {
      g.allCullable = 0;
      g.allUnclipped = 0;
      return;
    }
    const a = g.a, masks = g.masks, n = g.n;
    let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
    let allUnclipped = 1;
    for (let i = 0; i < n; i++) {
      const b = i * INST;
      const grow = groupGrow(a, b);
      if (grow < 0 || !Number.isFinite(grow)) {
        g.allCullable = 0;
        g.allUnclipped = 0;
        return;
      }
      const x = a[b], y = a[b + 1], w = a[b + 2], ht = a[b + 3];
      const c0 = a[b + 16], c1 = a[b + 17], c2 = a[b + 18], c3 = a[b + 19];
      if (!Number.isFinite(x) || !Number.isFinite(y) || !Number.isFinite(w) || !Number.isFinite(ht) ||
          !Number.isFinite(c0) || !Number.isFinite(c1) || !Number.isFinite(c2) || !Number.isFinite(c3)) {
        g.allCullable = 0;
        g.allUnclipped = 0;
        return;
      }
      const xw = x + w, yh = y + ht;
      const qx0 = Math.min(x, xw) - grow, qx1 = Math.max(x, xw) + grow;
      const qy0 = Math.min(y, yh) - grow, qy1 = Math.max(y, yh) + grow;
      if (qx0 < minX) minX = qx0;
      if (qx1 > maxX) maxX = qx1;
      if (qy0 < minY) minY = qy0;
      if (qy1 > maxY) maxY = qy1;
      if (allUnclipped) {
        const noRound = !(a[b + 24] > 0 || a[b + 25] > 0 || a[b + 26] > 0 || a[b + 27] > 0) &&
                        !(a[b + 44] > 0 || a[b + 45] > 0 || a[b + 46] > 0 || a[b + 47] > 0);
        const m4 = masks[i] & 0xF;
        // Require [-1e5, 1e5] so float32 ULP <= 0.0078125 << groupOutside's 2pt tolerance.
        const clipCovers = m4 === 0xF
          ? (c0 <= qx0 && c2 >= qx1 && c1 <= qy0 && c3 >= qy1)
          : (m4 === 0 && c0 <= -1e5 && c2 >= 1e5 && c1 <= -1e5 && c3 >= 1e5);
        if (!noRound || !clipCovers) allUnclipped = 0;
      }
    }
    g.minX = minX; g.minY = minY; g.maxX = maxX; g.maxY = maxY;
    g.allCullable = 1;
    g.allUnclipped = (allUnclipped && minX >= -1e5 && maxX <= 1e5 && minY >= -1e5 && maxY <= 1e5) ? 1 : 0;
  }

  function groupCalcCopy(g) {
    const a = g.a, n = g.n;
    // Conservative stationary leaf proof. A lens changes child accounting,
    // and adding +0 can change the bits of a negative zero or NaN.
    const u = new Uint32Array(a.buffer, a.byteOffset, n * INST);
    for (let i = 0; i < n; i++) {
      const b = i * INST;
      if (Math.round(a[b + 5]) === 8) return 0;
      const grow = groupGrow(a, b);
      if (grow >= 0 && groupOutside(a, b, grow)) return 0;
      for (let j = b, end = b + INST; j < end; j++) {
        const w = u[j];
        if (w === 0x80000000 || (w & 0x7fffffff) > 0x7f800000) return 0;
      }
    }
    return 1;
  }

  H.groupSet = (id, inst, moves, n) => {
    if (id <= 0) return;
    if (!(n > 0) || inst.length < n * INST || moves.length < n) {
      groups.delete(id);
      return;
    }
    // Own both arrays before Wasm can grow its memory or reuse its scratch.
    const a = new Float32Array(n * INST), masks = new Int32Array(n);
    a.set(inst.length === a.length ? inst : inst.subarray(0, a.length));
    // Direct loop beats Int32Array.set(Float64Array) in V8 across N=10..1024
    // (bridge always passes f64View) and guarantees exact ToInt32 semantics.
    for (let i = 0; i < n; i++) masks[i] = moves[i];
    let heads = false;
    for (let i = 0; i < n; i++) {
      if (a[i * INST + 5] === 13) { heads = true; break; }
    }
    groups.set(id, {
      owner: winActive, a, masks, n, heads,
      allCullable: -1, allUnclipped: 0, minX: 0, minY: 0, maxX: 0, maxY: 0, copy: -1,
    });
  };

  function groupCut(a, b, h0, h1, h2, h3) {
    if (a[b + 16] < h0) a[b + 16] = h0;
    if (a[b + 17] < h1) a[b + 17] = h1;
    if (a[b + 18] > h2) a[b + 18] = h2;
    if (a[b + 19] > h3) a[b + 19] = h3;
  }

  function groupEmit(a, b, mask, dx, dy, h0, h1, h2, h3, hasH, cut) {
    const grow = lensLeft ? -1 : groupGrow(a, b);
    if (grow >= 0 && cut) {
      const x = a[b], y = a[b + 1], w = a[b + 2], ht = a[b + 3];
      if (h2 < h0 || h3 < h1 ||
          Math.max(x, x + w) + dx + grow < h0 - 2 || Math.min(x, x + w) + dx - grow > h2 + 2 ||
          Math.max(y, y + ht) + dy + grow < h1 - 2 || Math.min(y, y + ht) + dy - grow > h3 + 2) return;
    }
    const o = written * INST, f = expanded;
    f.set(a.subarray(b, b + INST), o);
    if (hasH) {
      // Each assignment rounds to float32, including the addition of signed zero.
      f[o] += dx; f[o + 1] += dy;
      if (mask !== 0) {
        if (mask & 0xF) {
          if (mask & 1) f[o + 16] += dx;
          if (mask & 2) f[o + 17] += dy;
          if (mask & 4) f[o + 18] += dx;
          if (mask & 8) f[o + 19] += dy;
        }
        if (mask & 0xF0) {
          if (mask & 16) f[o + 40] += dx;
          if (mask & 32) f[o + 41] += dy;
          if (mask & 64) f[o + 42] += dx;
          if (mask & 128) f[o + 43] += dy;
        }
        if (mask & 0x3C000) {
          if (mask & 16384) f[o + 60] += dx;
          if (mask & 32768) f[o + 61] += dy;
          if (mask & 65536) f[o + 62] += dx;
          if (mask & 131072) f[o + 63] += dy;
        }
      }
      if (grow < 0 && f[o + 5] === 17) {
        f[o + 32] += dx; f[o + 33] += dy;
        f[o + 34] += dx; f[o + 35] += dy;
        f[o + 36] += dx; f[o + 37] += dy;
        f[o + 38] += dx; f[o + 39] += dy;
      } else if (mask & 0x1F00) {
        if (mask & 256) { f[o + 33] += dx; f[o + 34] += dy; }
        if (mask & 512) f[o + 52] += dy;
        if (mask & 1024) f[o + 54] += dy;
        if (mask & 2048) f[o + 56] += dx;
        if (mask & 4096) f[o + 58] += dx;
      }
      if (cut) groupCut(f, o, h0, h1, h2, h3);
    }
    if (grow >= 0 && groupOutside(f, o, grow)) return;
    written++;
    if (lensLeft) lensLeft--;
    else if (Math.round(f[o + 5]) === 8) lensLeft = Math.max(0, Math.trunc(Math.fround(f[o + 12] + 0.5)));
  }

  function groupOut(h, p, room, depth) {
    const n = Math.min(room, Math.max(1, h[p + 14] | 0));
    const g = depth < groupDepth && groups.get(h[p + 12] | 0);
    const first = h[p + 13] | 0;
    let used = 0;
    if (g && g.owner === winActive && (g.heads || (first >= 0 && first <= g.n - n))) {
      const dx = h[p], dy = h[p + 1];
      const h0 = h[p + 16], h1 = h[p + 17], h2 = h[p + 18], h3 = h[p + 19];
      const cut = !!(h0 || h1 || h2 || h3);
      if (!g.heads && !lensLeft) {
        if ((!depth && h[p + 11] >= 1) || cut) {
          if (g.allCullable < 0) groupCalcBounds(g);
          if (g.allCullable) {
            if (!depth && h[p + 11] >= 1) return n;
            if (cut) {
              if (h2 < h0 || h3 < h1) return n;
              // Guard float64 non-associativity between (max+dx)+grow and (max+grow)+dx.
              if (g.maxX <= 1e8 && g.minX >= -1e8 && g.maxY <= 1e8 && g.minY >= -1e8 &&
                  dx >= -1e8 && dx <= 1e8 && dy >= -1e8 && dy <= 1e8 &&
                  (g.maxX + dx < h0 - 2.0001 || g.minX + dx > h2 + 2.0001 ||
                   g.maxY + dy < h1 - 2.0001 || g.minY + dy > h3 + 2.0001)) return n;
              if (g.allUnclipped &&
                  g.minX + dx >= h0 && g.maxX + dx <= h2 &&
                  g.minY + dy >= h1 && g.maxY + dy <= h3 &&
                  g.minX + dx >= -1e5 && g.maxX + dx <= 1e5 &&
                  g.minY + dy >= -1e5 && g.maxY + dy <= 1e5) {
                const startO = written * INST, f = expanded, masks = g.masks;
                f.set(first === 0 && n === g.n ? g.a : g.a.subarray(first * INST, (first + n) * INST), startO);
                for (let i = 0; i < n; i++) {
                  const o = startO + i * INST, m = masks[first + i];
                  f[o] += dx; f[o + 1] += dy;
                  if (m !== 0) {
                    if (m & 0xF) { f[o + 16] += dx; f[o + 17] += dy; f[o + 18] += dx; f[o + 19] += dy; }
                    if (m & 0xF0) {
                      if (m & 16) f[o + 40] += dx;
                      if (m & 32) f[o + 41] += dy;
                      if (m & 64) f[o + 42] += dx;
                      if (m & 128) f[o + 43] += dy;
                    }
                    if (m & 0x3C000) {
                      if (m & 16384) f[o + 60] += dx;
                      if (m & 32768) f[o + 61] += dy;
                      if (m & 65536) f[o + 62] += dx;
                      if (m & 131072) f[o + 63] += dy;
                    }
                    if (m & 0x1F00) {
                      if (m & 256) { f[o + 33] += dx; f[o + 34] += dy; }
                      if (m & 512) f[o + 52] += dy;
                      if (m & 1024) f[o + 54] += dy;
                      if (m & 2048) f[o + 56] += dx;
                      if (m & 4096) f[o + 58] += dx;
                    }
                  }
                  if (f[o + 16] < h0) f[o + 16] = h0;
                  if (f[o + 17] < h1) f[o + 17] = h1;
                  if (f[o + 18] > h2) f[o + 18] = h2;
                  if (f[o + 19] > h3) f[o + 19] = h3;
                }
                written += n;
                return n;
              }
            }
          }
        }
        if (!cut && dx === 0 && dy === 0) {
          if (g.copy < 0) g.copy = groupCalcCopy(g);
          if (g.copy) {
            expanded.set(first === 0 && n === g.n ? g.a : g.a.subarray(first * INST, (first + n) * INST), written * INST);
            written += n;
            return n;
          }
        }
      }
      const ga = g.a, masks = g.masks;
      for (let i = g.heads ? 0 : first; i < g.n && used < n; i++) {
        const b = i * INST;
        if (ga[b + 5] !== 13) {
          groupEmit(ga, b, masks[i], dx, dy, h0, h1, h2, h3, true, cut);
          used++;
          continue;
        }
        const q = depth * 20;
        headers.set(ga.subarray(b, b + 20), q);
        headers[q] += dx; headers[q + 1] += dy;
        // Propagate the pieces offset through headers only. As in groups.h,
        // kind 11 samples the atlas and its leaf index stays unchanged.
        headers[q + 15] += h[p + 15];
        if (cut) {
          if (headers[q + 16] || headers[q + 17] || headers[q + 18] || headers[q + 19]) groupCut(headers, q, h0, h1, h2, h3);
          else {
            headers[q + 16] = h0; headers[q + 17] = h1; headers[q + 18] = h2; headers[q + 19] = h3;
          }
        }
        used += groupOut(headers, q, n - used, depth + 1);
      }
    }
    const pad = Math.min(n - used, lensLeft);
    if (pad) {
      expanded.fill(0, written * INST, (written + pad) * INST);
      written += pad;
      lensLeft -= pad;
    }
    return n;
  }

  function groupFade(start, fade) {
    const f = expanded, keep = 1 - fade;
    let depth = 0;
    for (let i = start; i < written; i++) {
      const b = i * INST, k = f[b + 5];
      if (k === 14) { depth++; continue; }
      if (k === 15) depth = Math.max(0, depth - 1);
      if (depth) continue;
      f[b + 11] *= keep;
      if (k === 0 || k === 16) f[b + 15] *= keep;
      else if ((k === 1 && f[b + 4] > 0.5) ||
               (k === 11 && f[b + 23] === 0 && (f[b + 21] || f[b + 22]))) f[b + 39] *= keep;
    }
  }

  // Scratch is consumed synchronously. Each backend keeps its own flat f32
  // frame for replays, independent of subsequent group changes and drops.
  function expandGroups(buf, n) {
    let first = 0;
    while (first < n && buf[first * INST + 5] !== 13) first++;
    if (first >= n) return false;
    if (expanded.length < n * INST) expanded = new Float32Array(2 * n * INST);
    written = lensLeft = 0;
    for (let i = 0; i < n;) {
      const b = i * INST;
      if (buf[b + 5] !== 13) {
        groupEmit(buf, b, 0, 0, 0, 0, 0, 0, 0, false, false);
        i++;
      } else {
        const start = written;
        i += groupOut(buf, b, n - i, 0);
        if (buf[b + 11]) groupFade(start, buf[b + 11]);
      }
    }
    return true;
  }

  H.present = (buf, n, r, g, b) => {
    // A quiet frame never reads its buffer. Keep this path independent of list size.
    if (!(dirtyTold && renderBackend.canPresentQuiet?.()) && expandGroups(buf, n)) { buf = expanded; n = written; }
    const status = renderBackend.present(buf, n, r, g, b);
    if (status === 'deferred' && winActive === 0) frameDeferredThisTick = true;
    if (refFrameName !== null && status === 'presented') captureRefFrame();
    return status;
  };
  // Whether the frame being presented draws nothing again (h_present told it of no part: render_dirty(0, 0, 0, 0))
  // over a picture kept whole in cv, the size of the canvas, nothing in it drawn short (missing) and no adaptive
  // glass easing: then nothing of it is copied, uploaded or drawn, and the canvas is left alone (a canvas not drawn
  // into keeps showing the last frame drawn into it). Not where a picture is read back after it (a run to a declared
  // moment, an offscreen render, H.refFrame): those read the drawing buffer, which only a frame drawn fills.
  // A pointer moved over the canvas, changing nothing, uploaded the whole frame and its shapes' pieces each time.
  // Whether the frame being presented was told to draw nothing again over the picture kept whole in cv.
  function toldUnchanged() {
    return dirtyTold && !dirtyWhole && !shiftHas && dirty.length === 0 && !missing && !!cv && cvOk &&
      cv.w === canvas.width && cv.h === canvas.height;
  }
  function canPresentQuiet() {
    return toldUnchanged() && !adSettling && !videoPending() && shotAt < 0 && !rendering && refFrameName === null;
  }
  function presentQuiet() {
    if (!canPresentQuiet()) return false;
    dirtyTold = false;
    return true;
  }

  // The frame's `n` instances (in f32, its ground after them) and its shapes' pieces into the GPU's buffer and texture:
  // once a frame (H.present), each part drawn from them.
  // uploadedFor: the count of the frame the GPU holds, -1 where f32 has been written since (another frame, a layer's).
  let uploadedFor = -1;
  // The frame's n instances and its ground after them, straight from f32 (nothing copied): its whole rows of 64 at
  // once, then the rest of a row. instTex made taller (twice, to GL_MAX_TEXTURE_SIZE rows) where it cannot hold them.
  function frameUpload(n) {
    if (uploadedFor === n) return;
    const m = n + 1;
    let rows = Math.max(1, Math.ceil(m / 64));
    if (rows > maxTex2d) {
      // (more instances than one texture holds: those past it not drawn as they are)
      console.warn('invar: instances past ' + maxTex2d * 64 + ' not drawn: ' + m);
      rows = maxTex2d;
    }
    if (!instTex || rows > instTexRows) {
      let want = instTexRows || 16;
      while (want < rows) want *= 2;
      if (want > maxTex2d) want = rows;
      if (instTex) gl.deleteTexture(instTex);
      instTex = instTexMake(INST_TEX_W, want);
      instTexRows = want;
    }
    gl.activeTexture(gl.TEXTURE6);
    gl.bindTexture(gl.TEXTURE_2D, instTex);
    const k = Math.min(m, rows * 64), full = k >> 6, rem = k & 63;
    if (full > 0) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, INST_TEX_W, full, gl.RGBA, gl.FLOAT, f32, 0);
    if (rem > 0) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, full, rem * 16, 1, gl.RGBA, gl.FLOAT, f32, full * 64 * INST);
    gl.activeTexture(gl.TEXTURE0);
    // (atlas-sampled shapes: no trailing kind 12 segment upload)
    uploadedFor = n;
  }

  function sizeLevelsOnce(from, n) {
    let maxW = 0, maxH = 0, scanBound = 0;
    for (let s0 = from; s0 < n; ) {
      if (Math.round(f32[s0 * INST + 5]) === 8) {
        s0 += 1 + lensChildren(s0, n);
        continue;
      }
      const stid = f32[s0 * INST + 20] | 0;
      let e0 = s0 + 1;
      if (stid < 0) {
        while (e0 < n && (f32[e0 * INST + 20] | 0) === stid) e0++;
        if (stid !== scanBound) {
          scanBound = stid;
          // This sizing scan groups by texture alone and includes delegated ink.
          // Only reuse closure bounds when both describe the same capture.
          const cached = cutOn && !donorDelegatedCount && damageBounds.get(s0);
          const gm = cached && cached.end === e0 ? cached.m : grabOf(s0, e0, n);
          if (gm && (!cutOn || !outsideCut(gm, 0))) {
            if (gm.w > maxW) maxW = gm.w;
            if (gm.h > maxH) maxH = gm.h;
          }
        }
      }
      s0 = e0;
    }
    if (maxW > lvW || maxH > lvH) {
      ensureLevels(maxW, maxH);
      mainState();
    }
  }

  // The frame's `n` instances (in f32, its ground after them) drawn into `target`: `part`, only into `cut` over what
  // it holds, else all of it, cleared to the ground.
  function drawFrame(n, r, g, b, part, clearA = 1, tw = canvas.width, th = canvas.height, sc = dpr, clearSurface = false) {
    const savedClearBg = curClearBg;
    curClearBg = !!clearSurface && clearA < 0.999;
    try {
    captureKeys.clear();
    const len = n * INST;
    stripsOn = H.env('INVAR_STRIPS') !== '0';
    fastRectOn = H.env('INVAR_FAST_RECT') !== '0';
    drewMissing = false;
    cutOn = part;
    const origTarget = target;
    const origCutOn = cutOn;
    const origCut0 = cut[0], origCut1 = cut[1], origCut2 = cut[2], origCut3 = cut[3];
    curW = tw; curH = th; curScale = sc;
    gl.bindFramebuffer(gl.FRAMEBUFFER, target);
    gl.viewport(0, 0, tw, th);
    if (part) {
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(cut[0], cut[1], cut[2], cut[3]);
    } else {
      gl.disable(gl.SCISSOR_TEST);
    }
    // An opaque viewport fill can be the clear itself. Restrict this to exact
    // channel endpoints so even fractional coverage over that same colour is
    // a no-op. Keep the original instance indices and capture keys.
    let start = 0;
    // Bound highp edge rounding to less than half an RGBA8 step.
    if (n && clearA === 1 && fastRectOn && tw <= 4096 && th <= 4096 &&
        Number.isInteger(sc) && sc >= 1 && sc <= 4 &&
        f32[0] === 0 && f32[1] === 0 && f32[2] * sc === tw && f32[3] * sc === th &&
        f32[11] === 1 && (f32[8] === 0 || f32[8] === 1) &&
        (f32[9] === 0 || f32[9] === 1) && (f32[10] === 0 || f32[10] === 1) &&
        isRedundantClearRect(0, tw / sc, th / sc, f32[8], f32[9], f32[10])) {
      gl.clearColor(f32[8], f32[9], f32[10], 1);
      start = 1;
      while (start < n && isSimpleRect(start)) {
        const a = start * INST;
        if (f32[a + 8] !== f32[8] || f32[a + 9] !== f32[9] ||
            f32[a + 10] !== f32[10] || f32[a + 11] !== 1) break;
        start++;
      }
    } else {
      gl.clearColor(r, g, b, clearA);
    }
    gl.clear(gl.COLOR_BUFFER_BIT);
    if (n === 0) {
      if (part) {
        gl.disable(gl.SCISSOR_TEST);
        cutOn = false;
      }
      return;
    }
    // (what the frame draws with and is not linked yet, started side by side before any is waited for)
    const needed = startNeeded(n, sc);
    const boxProgram = clipProgram(16, PLAIN_BOX, needed);
    const glyphProgram = clipProgram(1, PLAIN_GLYPH, needed);
    bdTex = null;
    gmap.fill(0); guvc.fill(0); ggb.fill(0); gn = 0; gthrough = 0;
    adCurMask = 0;
    adFillUniforms();
    gl.bindVertexArray(vao);
    if (uploadedFor !== n) frameUpload(n);
    mainState();
    let pieces = n;
    while (pieces > 0 && Math.round(f32[(pieces - 1) * INST + 5]) === 12) pieces--;
    // (the frame's donors: presentCached's, else now)
    if (!donorPlanReady) computeDonorPlan(n, tw / sc, th / sc, sc);
    const donorOf = n > 0 ? donorOfBuf : null;
    const donors = new Map();
    donorPinnedSlots.clear();
    // one draw per run of instances showing the same image (slot 20) of one kind (its program: useProg), or sharing
    // one capture of glass (negative); WebGL has no base instance, so u_base_inst says where the run starts
    // (and per run of holes, kind 9: blended destination-out, their cover taken out where a native view shows)
    let bound = 0, shows = false, levelsSized = false, firstGlass = -1;
    if (!start && clearA >= 1 && sc > 0) {
      const cw = tw / sc, ch = th / sc;
      while (start < pieces && isRedundantClearRect(start, cw, ch, r, g, b)) start++;
    }
    const bstack = [];
    let bover = 0;
    const frameGlassClock = glassSlotsClock;
    const cutPad = 2 / (sc > 0 ? sc : 1);
    const cutPt = part ? [cut[0] / sc - cutPad, (th - (cut[1] + cut[3])) / sc - cutPad, (cut[0] + cut[2]) / sc + cutPad, (th - cut[1]) / sc + cutPad] : null;
    let cutBox = null;
    while (start < n) {
      const tid = f32[start * INST + 20] | 0;
      const kind = Math.round(f32[start * INST + 5]);
      if (kind === 12) { start++; continue; }
      if (resetsGlassBinding(kind)) bound = 0;
      if (kind === 14) {
        if (bstack.length >= BLUR_LAYERS) {
          bover++;
          start++;
          continue;
        }
        const bi = start * INST;
        const sigma = Math.abs(f32[bi + 7]);
        const passthrough = (sigma <= 0 && f32[bi + 6] > 0.5);
        // A group that holds nothing (all of it left out off the window) draws nothing.
        if (passthrough && start + 1 < n && Math.round(f32[bi + INST + 5]) === 15) {
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, standTex);
          start += 2;
          continue;
        }
        const [px0, py0, px1, py1] = blurLayerBounds(f32, bi, sigma, sc, tw, th);
        const bw = px1 - px0, bh = py1 - py0;
        const pb0 = th - (py0 + bh);
        if (bw <= 0 || bh <= 0 || (!passthrough && sigma <= 0)) {
          bstack.push({ px0, py0, pb0, w: bw, h: bh, sigma: passthrough ? -1 : sigma, active: false });
          start++;
          continue;
        }
        // A plain top-level layer writes only its margin-expanded composite.
        // Both rectangles are in bottom-left device pixels. Keep two pixels of slack.
        if (part && bstack.length === 0 &&
            (px1 + 2 <= cut[0] || px0 >= cut[0] + cut[2] + 2 ||
             pb0 + bh + 2 <= cut[1] || pb0 >= cut[1] + cut[3] + 2)) {
          const last = plainLayerEnd(start, n, true);
          if (last >= 0) {
            // Later post passes normalize UVs by the largest allocation so far.
            // Growing a pyramid also changes the framebuffer and texture binding.
            if (!passthrough && (!blPy || bw > blPyW || bh > blPyH)) {
              gl.activeTexture(gl.TEXTURE2);
              ensureBlurPy(bw, bh);
              mainState();
            }
            start = last + 1;
            continue;
          }
        }
        const depth = bstack.length;
        const layer = { px0, py0, pb0, w: bw, h: bh, sigma: passthrough ? -1 : sigma, active: true };
        if (!depth && !passthrough && sigma > 0 && Number.isFinite(sigma) && bw > 0 && bh > 0) {
          const last = plainLayerEnd(start, n);
          layer.bits = plainBlurBits(start, last);
          if (layer.bits && matchesBlur(layer, tw, th, sc)) {
            // Rejoin the normal pop for the current opacity, clips and GL bindings.
            layer.cachedLevel = blPyCache.k;
            bstack.push(layer);
            start = last;
            continue;
          }
        }
        // At the GL origin the child pixels already line up with level zero.
        // For plain fills above it, translate the viewport and GL scissors together.
        // Keep the canvas viewport size and the pyramid's own sample normalization.
        const origin = depth === 0 && !passthrough && px0 === 0 && pb0 === 0 && simpleBlurLayer(start, n);
        // plainLayerEnd and plainBlurBits exclude nesting, textures, adaptive ink
        // and rotation. Also reject strokes, donors, notches and interpolated fades.
        let shifted = depth === 0 && !passthrough && px0 === 0 && pb0 > 0 && !!layer.bits &&
          !lensPh && !lensVpW && !lensVpH && !lensOx && !lensOy && f32[bi + 5] === 14;
        if (shifted) {
          const end = start + 1 + layer.bits.length / INST;
          shifted = f32[end * INST + 5] === 15;
          for (let i = start + 1; shifted && i < end; i++) {
            const b = i * INST;
            shifted = f32[b + 5] === 0 && f32[b + 6] === 0 && f32[b + 21] === 0 &&
              f32[b + 22] === 0 && !(donorOf && donorOf[i]) &&
              f32[b + 53] === 0 && f32[b + 55] === 0 && f32[b + 57] === 0 && f32[b + 59] === 0;
          }
        }
        const direct = origin || shifted;
        if (direct) ensureBlurPy(bw, bh);
        else ensureBlurLayer(depth, tw, th);
        // An empty pair cannot draw directly. Keep both allocations: later
        // layers normalize their sample coordinates by the grown pyramid.
        if (depth === 0 && start + 1 < n &&
            f32[bi + 5] === 14 && f32[bi + INST + 5] === 15 &&
            f32[bi + 7] > 0 && Number.isFinite(sigma) &&
            clippedLayerMarker(bi) && clippedLayerMarker(bi + INST)) {
          ensureBlurPy(bw, bh);
          mainState();
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, standTex);
          start += 2;
          continue;
        }
        // If earlier captures were skipped, size in the original cut before
        // a nested capture can replace it with the layer's scissor.
        if (!levelsSized && firstGlass >= 0) {
          sizeLevelsOnce(firstGlass, n);
          levelsSized = true;
        }
        layer.direct = direct;
        bstack.push(layer);
        if (direct) blPyCache = null;
        target = direct ? blPy[0].fb : blFb[depth];
        cutOn = true;
        cut[0] = px0; cut[1] = pb0; cut[2] = bw; cut[3] = bh;
        gl.bindFramebuffer(gl.FRAMEBUFFER, target);
        gl.disable(gl.SCISSOR_TEST);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        mainState();
        start++;
        continue;
      }
      if (kind === 15) {
        if (bover > 0) {
          bover--;
          start++;
          continue;
        }
        if (bstack.length === 0) {
          start++;
          continue;
        }
        const L = bstack.pop();
        if (!L.active) {
          start++;
          continue;
        }
        const depth = bstack.length;
        const passthrough = L.sigma < 0;
        let k = L.cachedLevel ?? 0;
        if (!passthrough && L.cachedLevel === undefined) {
          blPyCache = null;
          if (!L.direct) ensureBlurPy(L.w, L.h);
          const bp = blurDownsamplePlan(L.sigma * sc, 3, false);
          k = bp.k;
          const sg = bp.sg;
          const lw = [L.w, 0, 0, 0], lh = [L.h, 0, 0, 0];
          for (let j = 1; j <= 3; j++) {
            lw[j] = (lw[j - 1] + 1) >> 1;
            lh[j] = (lh[j - 1] + 1) >> 1;
          }
          gl.disable(gl.BLEND);
          gl.disable(gl.SCISSOR_TEST);
          if (!L.direct) {
            gl.bindFramebuffer(gl.FRAMEBUFFER, blPy[0].fb);
            gl.clearColor(0, 0, 0, 0);
            gl.clear(gl.COLOR_BUFFER_BIT);
            gl.bindFramebuffer(gl.READ_FRAMEBUFFER, blFb[depth]);
            gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, blPy[0].fb);
            gl.blitFramebuffer(L.px0, L.pb0, L.px0 + L.w, L.pb0 + L.h, 0, 0, L.w, L.h, gl.COLOR_BUFFER_BIT, gl.NEAREST);
          }
          // (no passes where the context is lost: the copy shown as it is)
          let postOk = true;
          for (let j = 1; j <= k && postOk; j++) {
            postOk = postPass(blPy[j - 1], lw[j - 1], lh[j - 1], blPy[j], lw[j], lh[j], 1, 0, 0, 0, true);
          }
          if (postOk && sg > 0.3) {
            const tmp = blPyScratch(k);
            postOk = postPass(blPy[k], lw[k], lh[k], tmp, lw[k], lh[k], 2, sg, 1, 0, true) &&
              postPass(tmp, lw[k], lh[k], blPy[k], lw[k], lh[k], 2, sg, 0, 1, true);
          }
          if (!postOk) k = 0;
          else if (L.bits && blPy[k]?.t && !webglIsLost()) {
            blPyCache = { ...L, tw, th, sc, blPyW, blPyH, k, gamutP3: surfaceGamutP3 ? 1 : 0, bits: L.bits.slice() };
          }
        }
        let parent = bstack.length - 1;
        while (parent >= 0 && !bstack[parent].active) parent--;
        if (parent >= 0) {
          const P = bstack[parent];
          target = blFb[parent];
          cutOn = true;
          cut[0] = P.px0; cut[1] = P.pb0; cut[2] = P.w; cut[3] = P.h;
        } else {
          target = origTarget;
          cutOn = origCutOn;
          cut[0] = origCut0; cut[1] = origCut1; cut[2] = origCut2; cut[3] = origCut3;
        }
        mainState();
        blComp.set(f32.subarray(start * INST, (start + 1) * INST));
        blComp[0] = L.px0 / sc;
        blComp[1] = L.py0 / sc;
        blComp[2] = L.w / sc;
        blComp[3] = L.h / sc;
        blComp[4] = 0;
        blComp[5] = 4;
        blComp[6] = 0;
        blComp[7] = 0;
        blComp[8] = 1;
        blComp[9] = 1;
        blComp[10] = 1;
        if (passthrough) {
          blComp[12] = L.px0 / tw;
          blComp[13] = (L.pb0 + L.h) / th;
          blComp[14] = L.w / tw;
          blComp[15] = -L.h / th;
        } else {
          const d = 1 << k, W = blPy[k].w, Hh = blPy[k].h;
          blComp[12] = 0;
          blComp[13] = L.h / (d * Hh);
          blComp[14] = L.w / (d * W);
          blComp[15] = -L.h / (d * Hh);
        }
        blComp[20] = blComp[21] = blComp[22] = blComp[23] = 0;
        blComp.fill(0, 32, 40);
        useProg(4);
        setGamutUniform(surfaceGamutP3 ? 1 : 0);
        setImgMips(1);
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, passthrough ? blTex[depth] : blPy[k].t);
        compInst(blComp);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        gl.bindTexture(gl.TEXTURE_2D, instTex || standTex);
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, standTex);
        start++;
        continue;
      }
      if (kind === 8) {
        let childN = Math.round(f32[start * INST + 12]);
        if (childN < 0) childN = 0;
        if (start + 1 + childN > n) childN = n - start - 1;
        const hb = start * INST;
        if (childN <= 0 || f32[hb + 11] <= 0.001 || f32[hb + 2] <= 0 || f32[hb + 3] <= 0) {
          start += 1 + childN;
          continue;
        }
        glassDrawn = true;
        const scF = rtScale();
        const blurPt = Math.max(f32[hb + 7], 0);
        const refrPt = Math.max(f32[hb + 14], 0);
        const margin = blurPt * 3 + refrPt + 4;
        let x0 = f32[hb], y0 = f32[hb + 1], x1 = f32[hb] + f32[hb + 2], y1 = f32[hb + 1] + f32[hb + 3];
        let cx0 = 1e9, cy0 = 1e9, cx1 = -1e9, cy1 = -1e9, cHasRot = false, cAny = false;
        for (let ci = start + 1; ci < start + 1 + childN; ci++) {
          const cb = ci * INST;
          const ck = Math.round(f32[cb + 5]);
          if (ck === 12 || f32[cb + 2] <= 0 || f32[cb + 3] <= 0) continue;
          if (ck !== 17 && f32[cb + 32] !== 0) cHasRot = true;
          const hasTail = ck === 0 && f32[cb + 23] < -0.5 && f32[cb + 21] === 0 && f32[cb + 22] === 0;
          const grow = ck === 2 ? Math.abs(f32[cb + 7]) * 3 + (f32[cb + 20] <= -2.5 ? 14 : 2) : (hasTail ? (f32[cb + 23] <= -2.5 ? 14 : 9) : 1);
          const bx0 = f32[cb] - grow, by0 = f32[cb + 1] - grow;
          const bx1 = f32[cb] + f32[cb + 2] + grow, by1 = f32[cb + 1] + f32[cb + 3] + grow;
          if (bx0 < x0) x0 = bx0;
          if (by0 < y0) y0 = by0;
          if (bx1 > x1) x1 = bx1;
          if (by1 > y1) y1 = by1;
          if (bx0 < cx0) cx0 = bx0;
          if (by0 < cy0) cy0 = by0;
          if (bx1 > cx1) cx1 = bx1;
          if (by1 > cy1) cy1 = by1;
          cAny = true;
        }
        if (!cAny) {
          start += 1 + childN;
          continue;
        }
        let bx0Lim = f32[hb] - margin, by0Lim = f32[hb + 1] - margin;
        let bx1Lim = f32[hb] + f32[hb + 2] + margin, by1Lim = f32[hb + 1] + f32[hb + 3] + margin;
        if (!cHasRot && f32[hb + 32] === 0) {
          const bpad = blurPt * 3 + 2;
          bx0Lim = Math.max(bx0Lim, cx0 - bpad);
          by0Lim = Math.max(by0Lim, cy0 - bpad);
          bx1Lim = Math.min(bx1Lim, cx1 + bpad);
          by1Lim = Math.min(by1Lim, cy1 + bpad);
          if (bx1Lim <= bx0Lim || by1Lim <= by0Lim) {
            start += 1 + childN;
            continue;
          }
        } else {
          bx0Lim = x0 - margin; by0Lim = y0 - margin;
          bx1Lim = x1 + margin; by1Lim = y1 + margin;
        }
        const ox = Math.floor(bx0Lim * scF) / scF;
        const oy = Math.floor(by0Lim * scF) / scF;
        const pw = Math.min(Math.max(1, Math.ceil((bx1Lim - ox) * scF)), Math.max(rtW(), 2048));
        const ph = Math.min(Math.max(1, Math.ceil((by1Lim - oy) * scF)), Math.max(rtH(), 2048));
        // Only the lens composite reaches the canvas. Preserve the allocation
        // history used by later lenses even when its children need no passes.
        if (cutPt && !bstack.length && !boxHits(cutBox || (cutBox = frameBoxes(frameIndex(n))), start, cutPt)) {
          // Missing child images still invalidate the retained canvas.
          for (let ci = start + 1; ci <= start + childN; ci++) {
            const id = f32[ci * INST + 20] | 0;
            if (id > 0 && id <= STREAM_TEX && !images.get(id)?.tex) drewMissing = true;
          }
          if (!lensLv || pw > lensW || ph > lensH) {
            gl.activeTexture(gl.TEXTURE2);
            ensureLensLevels(pw, ph);
            mainState();
          }
          start += 1 + childN;
          continue;
        }
        ensureLensLevels(pw, ph);
        const prevBd = bdTex;
        // Pass 1: render children into lensLv[0]
        gl.bindFramebuffer(gl.FRAMEBUFFER, lensLv[0].fb);
        // (u_bd off any lens level: one bound there by a lens before is drawn into now)
        gl.activeTexture(gl.TEXTURE2);
        gl.bindTexture(gl.TEXTURE_2D, standTex);
        gl.viewport(0, 0, pw, ph);
        gl.enable(gl.SCISSOR_TEST);
        gl.scissor(0, 0, pw, ph);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.disable(gl.SCISSOR_TEST);
        gl.enable(gl.BLEND);
        lensOx = ox; lensOy = oy; lensVpW = pw / scF; lensVpH = ph / scF; lensPh = ph;
        progGen++;
        let cs = start + 1, cendAll = start + 1 + childN;
        while (cs < cendAll) {
          const ctid = f32[cs * INST + 20] | 0;
          const ck = Math.round(f32[cs * INST + 5]);
          if (ck === 5 || ck === 6 || ck === 8 || ck === 9 || ck === 12 || ck === 14 || ck === 15 || ctid < 0) {
            cs++;
            continue;
          }
          const cown = hasOwnProg(ck);
          let ce = cs + 1;
          while (ce < cendAll && (f32[ce * INST + 20] | 0) === ctid) {
            const kk = Math.round(f32[ce * INST + 5]);
            if (kk === 5 || kk === 6 || kk === 8 || kk === 9 || kk === 12 || kk === 14 || kk === 15) break;
            if (cown ? kk !== ck : hasOwnProg(kk)) break;
            ce++;
          }
          let ct = standTex, cmips = 1, cIm = null;
          if (ctid > STREAM_TEX) {
            const st = texSourceOf(ctid);
            if (!st || !st.tex) { cs = ce; continue; }
            ct = st.tex;
            cIm = st;
          } else if (ctid > 0) {
            const im = images.get(ctid);
            if (im && im.tex) { ct = im.tex; cmips = im.mips || 1; cIm = im; }
            else drewMissing = true;
          }
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, ct);
          useProg(cown ? ck : MB_KINDS);
          setGamutUniform(gamutFlagsFor(ctid, cIm));
          setImgMips(cmips);
          drawRun(cs, ce - cs);
          cs = ce;
        }
        // Pass 2: optional downsample + separable Gaussian blur in RGBA8 (matching apple_render.m)
        const lw = [pw, (pw + 1) >> 1, (((pw + 1) >> 1) + 1) >> 1];
        const lh = [ph, (ph + 1) >> 1, (((ph + 1) >> 1) + 1) >> 1];
        const sp = blurPt * scF;
        let { k: lk, sg } = blurDownsamplePlan(sp, 2, true);
        if (sp > 0.25) {
          gl.disable(gl.BLEND);
          unbindPostExtra();
          let postOk = true;
          for (let j = 1; j <= lk && postOk; j++) {
            postOk = postPass(lensLv[j - 1], lw[j - 1], lh[j - 1], lensLv[j], lw[j], lh[j], 1, 0, 0, 0);
          }
          if (postOk && sg > 0.3) {
            postOk = postPass(lensLv[lk], lw[lk], lh[lk], lensLv[3], lw[lk], lh[lk], 2, sg, 1, 0) &&
              postPass(lensLv[3], lw[lk], lh[lk], lensLv[lk], lw[lk], lh[lk], 2, sg, 0, 1);
          }
          if (!postOk) lk = 0;
        } else {
          lk = 0;
        }
        // Pass 3: composite refracted & SDF-clipped foreground lens onto target
        lensOx = 0; lensOy = 0; lensVpW = 0; lensVpH = 0; lensPh = 0;
        bdTex = lensLv[lk].t;
        const W = lensLv[lk].w, H = lensLv[lk].h, dLv = 1 << lk;
        gmap[0] = scF / dLv / W; gmap[1] = -scF / dLv / H;
        gmap[2] = -(ox * scF) / dLv / W; gmap[3] = (ph + oy * scF) / dLv / H;
        guvc[0] = 0.5 / W; guvc[1] = 0.5 / H;
        guvc[2] = (lw[lk] - 0.5) / W; guvc[3] = (lh[lk] - 0.5) / H;
        mainState();
        useProg(8);
        drawRun(start, 1);
        bdTex = prevBd;
        gl.activeTexture(gl.TEXTURE2);
        gl.bindTexture(gl.TEXTURE_2D, bdTex || standTex);
        start += 1 + childN;
        continue;
      }
      const h = kind === 9;
      // (liquid outside a capture keeps the program of any kind: the merged liquid's has no single shape or droplet)
      const own = tid >= 0 && kind !== 6 && hasOwnProg(kind);
      const simple = tid === 0 && kind === 0 && isSimpleRect(start) && ensureProgRect();
      const basic = tid === 0 && !simple;
      const base = basic ? basicKind(kind, start * INST) : kind;
      let pk = base;
      if (basic && (base === 16 || base === 1) && plainClip(start * INST, sc)) {
        pk = base === 16 ? boxProgram : glyphProgram;
      }
      // (bare adaptive words a donor serves (donorOf below 0) a run of their own, drawn over its capture)
      const runDonor = (donorOf && tid >= 0) ? donorOf[start] : 0;
      let end = start + 1;
      while (end < n && (f32[end * INST + 20] | 0) === tid) {
        const k = Math.round(f32[end * INST + 5]);
        if (k === 8 || k === 14 || k === 15) break;
        if ((k === 9) !== h) break;
        if (tid < 0 ? k !== kind : (own ? k !== kind : (!h && hasOwnProg(k)))) break;
        if (tid === 0 && kind === 0 && isSimpleRect(end) !== simple) break;
        if (basic && (kind === 0 || kind === 11) && basicKind(kind, end * INST) !== base) break;
        if (tid >= 0 && (donorOf ? donorOf[end] : 0) !== runDonor) break;
        // Keep the run intact. Any admitted curved clip needs the full program startNeeded requested for it.
        if (pk !== base && !plainClip(end * INST, sc)) pk = base;
        end++;
      }
      if (tid < 0) {
        const newCapture = tid !== bound;
        glassDrawn = true;
        if (firstGlass < 0) firstGlass = start;
        // Reuse the whole capture, including merged shapes, margins and bare
        // ink. Keep candidate donors for subsequent runs across separate cuts.
        const cached = newCapture && part && !bstack.length && damageBounds.get(start);
        if (cached && cached.end === end && !donorEligTids.has(tid) && outsideCut(cached.m, 2)) {
          bound = tid;
          shows = false;
          start = end;
          continue;
        }
        if (!levelsSized) {
          levelsSized = true;
          sizeLevelsOnce(firstGlass, n);
        }
        if (tid !== bound) {
          shows = capture(start, end, n, pieces, r, g, b, frameGlassClock, donorOf);
          bound = tid;
          // (a donor's capture kept for the bare words it serves further on, its slot pinned till this is drawn)
          if (shows && bstack.length === 0 && lastCapturedSlotIdx >= 0 && donorEligTids.has(tid)) {
            donorPinnedSlots.add(lastCapturedSlotIdx);
            donors.set(tid, { bt: bdTex, map: Float32Array.from(gmap), uvc: Float32Array.from(guvc) });
          }
        }
        if (shows) {
          if (bstack.length === 0) adAdvanceCurMask(start, end, ggb, adFrameSerial, newCapture);
          // merged liquid (merge > 0): the group as one shape, drawn once; unmerged liquid: split by specialized kind
          const mergedLiquid = kind === 6 && f32[start * INST + 23] > 0;
          const drawGlassRun = (first, count, twoPass) => {
            if (twoPass && progCur && progCur.u.u_through) {
              const saved = gthrough;
              const uThr = progCur.u.u_through;
              for (let i = 0; i < count; i++) {
                const j = first + i;
                gthrough = 2;
                gl.uniform1f(uThr, 2);
                gl.blendFunc(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);
                drawRun(j, 1);
                gthrough = saved;
                gl.uniform1f(uThr, saved);
                gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
                drawRun(j, 1);
              }
              return;
            }
            drawRun(first, count);
          };
          if (kind === 6 && !mergedLiquid) {
            let rs = start;
            while (rs < end) {
              const gk = liquidKindFor(rs * INST);
              let re = rs + 1;
              while (re < end && liquidKindFor(re * INST) === gk) re++;
              useProg(clipProgram(gk, SHORT_INDEX[gk], needed));
              drawGlassRun(rs, re - rs, gthrough > 0.5);
              rs = re;
            }
          } else {
            const gkind = kind === 6 ? 6 : (hasOwnProg(kind) ? kind : MB_KINDS);
            useProg(gkind);
            drawGlassRun(start, mergedLiquid ? 1 : end - start, kind === 6 && gthrough > 0.5);
          }
        }
        start = end;
        continue;
      }
      // FS_RECT premultiplies by the fill alpha. Trim transparent ends (often a
      // full-window input surface), keeping a single draw across interior gaps.
      const next = end;
      if (simple) {
        while (start < end && f32[start * INST + 11] === 0) start++;
        if (start === end) continue;
        while (f32[(end - 1) * INST + 11] === 0) end--;
      }
      // (bare words a donor serves: drawn over its capture, the one bound put back after)
      if (cutOn && cutPt && bstack.length === 0 && !h && kind !== 17 && (tid === 0 || tid > STREAM_TEX || (images.get(tid)?.tex))) {
        const cbox = cutBox || (cutBox = frameBoxes(frameIndex(n)));
        let hitCut = false;
        for (let ci = start; ci < end; ci++) {
          if (boxHits(cbox, ci, cutPt)) { hitCut = true; break; }
        }
        if (!hitCut) {
          start = next;
          continue;
        }
      }
      let swappedDonor = false;
      let prevBdD = null, prevMapD = null, prevUvcD = null;
      if (runDonor < 0) {
        const d = donors.get(runDonor);
        if (d) {
          prevBdD = bdTex;
          prevMapD = Float32Array.from(gmap);
          prevUvcD = Float32Array.from(guvc);
          bdTex = d.bt;
          gmap.set(d.map);
          guvc.set(d.uvc);
          gl.activeTexture(gl.TEXTURE2);
          gl.bindTexture(gl.TEXTURE_2D, bdTex || standTex);
          progGen++;
          swappedDonor = true;
        }
      }
      const unswapDonor = () => {
        if (!swappedDonor) return;
        bdTex = prevBdD; gmap.set(prevMapD); guvc.set(prevUvcD);
        gl.activeTexture(gl.TEXTURE2);
        gl.bindTexture(gl.TEXTURE_2D, bdTex || standTex);
        progGen++;
      };
      if (simple) {
        progNow = progRect;
        useGl(progRect);
        gl.uniform2f(urVp, tw / sc, th / sc);
        gl.uniform1f(urScale, sc);
        gl.uniform1f(urTop, th - blurBottom());
        gl.uniform1i(urBlur, drawingBlurLayer());
      } else {
        if (basic && own) pk = clipProgram(pk, SHORT_INDEX[pk], needed);
        useProg(own ? pk : MB_KINDS);
      }
      // a stream's picture (STREAM_TEX + its id): nothing until a frame of its own shows; a hole's image is its
      // view's (packages/hostapi/src/00_init_order.pion view_tex_base + its id), the element under the canvas here
      // (in a window beside the page, its own texture of each: slotTex)
      const im = h ? null : texSourceOf(tid);
      const local = winActive === 0 || (tid > VIEW_TEX && tid <= LAYER_TEX);
      const tex = !im || !im.tex ? null : local ? im.tex : slotTex(wins[winActive], tid, im);
      if (!h && tid > STREAM_TEX && !tex) {
        if (tid > LAYER_TEX) drewMissing = true;
        unswapDonor();
        start = next;
        continue;
      }
      if (!h && tid > 0 && tid <= STREAM_TEX && !tex) drewMissing = true;
      gl.activeTexture(gl.TEXTURE1);
      gl.bindTexture(gl.TEXTURE_2D, tex || standTex);
      if (!simple) {
        let texP3Override = undefined;
        if (!h && !local && tid > 0 && tid <= VIEW_TEX) {
          const se = wins[winActive] && wins[winActive].texs ? wins[winActive].texs.get(tid) : null;
          if (se && se.gamutP3 !== undefined) texP3Override = se.gamutP3;
        }
        setGamutUniform(h ? (surfaceGamutP3 ? 1 : 0) : gamutFlagsFor(tid, im, texP3Override));
        setImgMips(tex && tid > 0 && tid <= STREAM_TEX && im && im.mips ? im.mips : 1);
      }
      if (h) {
        // destination-out: the hole's cover taken out of what is under it (its antialiased edge too)
        gl.enable(gl.BLEND);
        gl.blendFunc(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);
        drawRun(start, end - start);
        gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
      } else if (tid === 0) {
        drawBanded(start, end, n);
      } else {
        drawRun(start, end - start);
      }
      unswapDonor();
      start = next;
    }
    donorPinnedSlots.clear();
    if (bstack.length > 0) {
      target = origTarget;
      cutOn = origCutOn;
      cut[0] = origCut0; cut[1] = origCut1; cut[2] = origCut2; cut[3] = origCut3;
      gl.bindFramebuffer(gl.FRAMEBUFFER, target);
    }
    if (part || bstack.length > 0) gl.disable(gl.SCISSOR_TEST);
    cutOn = false;
    } finally {
      curClearBg = savedClearBg;
    }
  }

  // ---- native views over the canvas (packages/ui/src/native.pion) ----
  // DOM elements in a layer under the canvas, shown through its holes: a <video> whose bytes come through the app
  // (read in parts, then played from a Blob), a sandboxed <iframe> (scripts only) for a page of HTML, the frame of
  // H.siteFrame for a site where the page has one (a host of its own, whose service worker hands every request of the
  // site's page here over a port: the preview bridge defines the messages).
  const views = new Map();
  // NativeView::video and its hole share the view_tex_base + id assigned by ui.
  // Only a hole sampled by a later capture needs a GPU picture. Use the picture
  // primitive in that exact draw position, including the hole's UVs and clips.
  const VIEW_TEX = 8388608;
  // a view whose picture is a <video>'s: a player's (kind 1) or a camera's (kind 6)
  const isVideo = (v) => v.kind === 1 || v.kind === 6;
  function freeVideoPicture(v) {
    if (v.inPicture && !stopped) inWin(v.wid, () => {
      uploadedFor = startNeededGen = -1;
      dirtyWhole = true;
    });
    if (v.tex) v.context.deleteTexture(v.tex);
    if (v.wgpuTex) destroyWgpuTex(v.wgpuTex);
    v.tex = v.context = v.wgpuTex = v.wgpuView = null;
    v.videoRect = null;
    v.inPicture = v.videoValid = false;
  }
  function videoChanged(v) {
    if (v.videoDenied) return;
    v.videoDirty = true;
    if (v.videoRect && !stopped && !v.doc.hidden) inWin(v.wid, () => scheduleAdRaf(v.wid));
  }
  function videoPending() {
    for (const v of views.values()) {
      if (v.wid === winActive && v.videoRect && v.videoDirty && !v.doc.hidden) return true;
    }
    return false;
  }
  function uploadVideo(v) {
    const el = v.el, w = el.videoWidth, h = el.videoHeight;
    if (el.readyState < 2 || !w || !h || el.error || v.doc.hidden) return false;
    if (v.videoDenied) return false;
    const gpu = isWgpuActive();
    if (gpu ? v.wgpuView : v.tex && v.context === gl && v.glGen === glGen) {
      if (!v.videoDirty) return v.videoValid;
    }
    try {
      if (gpu) {
        if (!wgpuUploadStream(v, el)) return false;
      } else {
        if (!gl || gl.isContextLost() || w > maxTex2d || h > maxTex2d) return false;
        gl.activeTexture(gl.TEXTURE1);
        if (!v.tex || v.context !== gl || v.glGen !== glGen) {
          if (v.tex) v.context.deleteTexture(v.tex);
          v.context = gl;
          v.glGen = glGen;
          v.tex = newTex();
          if (!v.tex) return false;
        }
        gl.bindTexture(gl.TEXTURE_2D, v.tex);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, el);
        v.gamutP3 = (gl.unpackColorSpace === 'display-p3') ? 1 : 0;
      }
    } catch (err) {
      if (err?.name === 'SecurityError') v.videoDenied = true;
      return false;
    }
    streamShows++;
    return true;
  }
  function withVideoPictures(n, draw) {
    if (!views.size) return draw();
    curW = canvas.width; curH = canvas.height; curScale = dpr;
    const ix = frameIndex(n), promoted = [], arr = f32;
    for (const v of views.values()) {
      if (isVideo(v) && v.wid === winActive) v.sampled = false;
    }
    for (let q = 0; q < ix.holesN; q++) {
      const i = ix.holes[q], b = i * INST;
      const v = views.get(arr[b + 20] - VIEW_TEX);
      if (!v || !isVideo(v) || v.wid !== winActive || v.clip.style.display === 'none') continue;
      const x = Math.max(0, arr[b], arr[b + 16]), y = Math.max(0, arr[b + 1], arr[b + 17]);
      const r = Math.min(curW / dpr, arr[b] + arr[b + 2], arr[b + 18]);
      const bot = Math.min(curH / dpr, arr[b + 1] + arr[b + 3], arr[b + 19]);
      if (r <= x || bot <= y) continue;
      for (const [tid, at] of ix.tidAt) {
        if (at[0] <= i || (ix.kind[at[0]] !== 5 && ix.kind[at[0]] !== 6)) continue;
        const g = captureExt(ix, tid, n, dpr, null);
        if (!g || r <= g[0] || x >= g[2] || bot <= g[1] || y >= g[3]) continue;
        const was = v.videoRect, shown = !!v.inPicture;
        v.sampled = true;
        v.videoRect = [x, y, r - x, bot - y];
        v.inPicture = v.videoValid = uploadVideo(v);
        // A cached present can cross the hole/picture boundary without a new
        // instance buffer from the app. Re-select shaders and upload the new kind.
        if (shown !== v.inPicture) {
          uploadedFor = startNeededGen = -1;
          if (!v.inPicture) streamShows++;
        }
        if (dirtyTold && !dirtyWhole && (shown !== v.inPicture || (v.inPicture && v.videoDirty))) {
          dirty.push(v.videoRect);
          if (was && shiftHas) dirty.push(was);
        }
        v.videoDirty = v.doc.hidden;
        if (v.inPicture) promoted.push(i);
        break;
      }
    }
    for (const v of views.values()) {
      if (v.wid !== winActive || !v.videoRect || v.sampled) continue;
      if (v.inPicture) {
        uploadedFor = startNeededGen = -1;
        streamShows++;
      }
      if (v.inPicture && dirtyTold && !dirtyWhole) {
        const [x, y, w, h] = v.videoRect;
        dirty.push(v.videoRect);
        if (shiftHas) dirty.push([x + shiftDxPx / dpr, y + shiftDyPx / dpr, w, h]);
      }
      v.videoRect = null;
      v.inPicture = false;
    }
    if (!promoted.length) return draw();
    // A picture and a hole have the same reachBox. Keep the frame index,
    // including the original list of holes, across cached video frames.
    for (const i of promoted) ix.kind[i] = arr[i * INST + 5] = 4;
    try { return draw(); }
    finally {
      for (const i of promoted) {
        arr[i * INST + 5] = 9;
        if (ix.f32 === arr) ix.kind[i] = 9;
      }
    }
  }

  // each frame of a <video>'s picture shown as it plays (a sound's: each of the page's frames), told: a player's, a
  // camera's
  // (whether they are followed, and the one asked next, kept on the view: stopFrames lets them go, so that its playing
  // again (a camera turned to the other one) follows them anew. Each following is of a generation, frameGen: a frame
  // of one let go of that comes all the same is of the stream before, and touches nothing of this one's)
  function followFrames(id, v, el) {
    v.frameGen = 0;
    v.frameGoing = false;
    v.frameRequest = null;
    v.frameRaf = null;
    v.frameStamp = null;
    const frame = (gen, meta) => {
      if (gen !== v.frameGen) return;
      v.frameRequest = null;
      v.frameRaf = null;
      if (stopped || !views.has(id)) { v.frameGoing = false; return; }
      const stamp = meta ? meta.presentedFrames : el.getVideoPlaybackQuality?.().totalVideoFrames ?? el.currentTime;
      if (stamp !== v.frameStamp) { v.frameStamp = stamp; videoChanged(v); camLuma(id, v); }
      stood(id);
      if (!stopped && !el.paused && !el.ended && views.has(id)) go();
      else v.frameGoing = false;
    };
    const go = () => {
      if (stopped) { v.frameGoing = false; return; }
      const gen = v.frameGen;
      if (el.videoWidth && el.requestVideoFrameCallback) v.frameRequest = el.requestVideoFrameCallback((_, meta) => frame(gen, meta));
      else v.frameRaf = requestAnimationFrame(() => frame(gen));
    };
    el.addEventListener('playing', () => { if (!stopped && !v.frameGoing) { v.frameGoing = true; go(); } });
  }
  // its frames no longer followed: the one asked called off, whichever way it was asked, and the last one's stamp
  // forgotten (another stream counts its frames from 1 again)
  function stopFrames(v) {
    if (v.frameRequest != null) v.el.cancelVideoFrameCallback?.(v.frameRequest);
    if (v.frameRaf != null) cancelAnimationFrame(v.frameRaf);
    v.frameRequest = v.frameRaf = v.frameStamp = null;
    v.frameGoing = false;
    v.frameGen++;
  }

  // ---- a camera's live preview (kind 6, ui's NativeView::camera) ----
  // A muted inline <video> of getUserMedia's stream, shown and sampled as a player's is; the front camera mirrored
  // alike in its element, the picture sampled (ui mirrors the hole's c2) and a frame grabbed. Each ask is of a
  // generation (camGen): one answered after the view closed or turned to the other camera has every track of its
  // stream stopped at once, never shown, so no camera stays held.
  const CAM_DENIED = -5, CAM_UNAVAILABLE = -6;
  function camTracksStop(stream) {
    let tracks = [];
    try { tracks = stream && typeof stream.getTracks === 'function' ? stream.getTracks() : []; } catch (_) { tracks = []; }
    for (const tr of tracks) {
      try { tr.stop(); } catch (_) {}
    }
  }
  // what the browser said refused or failed: refused by the person, the system or the page's policy; else none to be had
  function camCode(err) {
    const n = err && err.name;
    return n === 'NotAllowedError' || n === 'PermissionDeniedError' || n === 'SecurityError' ? CAM_DENIED : CAM_UNAVAILABLE;
  }
  const camLive = (id, v, gen) => !stopped && views.get(id) === v && v.camGen === gen;
  // the camera it shows let go of at once: its tracks stopped, its element emptied, its frames no longer followed,
  // its picture freed, its frame of brightness (asked for, or not taken yet) dropped
  function camStop(v) {
    const s = v.stream;
    v.stream = null;
    v.lumaAsk = v.luma = null;
    camTracksStop(s);
    stopFrames(v);
    try { v.el.pause?.(); } catch (_) {}
    v.el.srcObject = null;
    freeVideoPicture(v);
  }
  // mirrored as the camera it shows faces (v.mirrored: as asked until the camera got says otherwise), in its element
  // and its corners where it is placed (in the window it is in, not the one in place: view_control 30 from another)
  function camMirror(v) {
    v.el.style.transform = v.mirrored ? 'scaleX(-1)' : '';
    if (v.placed) inWin(v.wid || 0, () => H.viewPlace(v.id, ...v.placed));
  }
  function camFail(id, v, code) {
    camStop(v);
    v.state = code;
    v.info[3] = v.info[4] = v.info[6] = v.info[7] = 0;
    ready(id, v, -1);
    stood(id);
  }
  // A frame of its brightness asked for (view_control 31), copied from the next frame the camera shows, once, then the
  // app woken to take it (viewLuma): never one nobody asked for. Upright, and not mirrored, a front camera's neither
  // (what a code in it is read from). A frame that cannot be read leaves the ask to the next.
  function camLuma(id, v) {
    const ask = v.lumaAsk, el = v.el;
    if (!ask || !v.stream || !camLive(id, v, ask.gen) || !(el.readyState >= 2)) return;
    const vw = el.videoWidth | 0, vh = el.videoHeight | 0;
    if (vw <= 0 || vh <= 0) return;
    const k = ask.max > 0 ? Math.min(1, ask.max / Math.max(vw, vh)) : 1;
    const w = Math.max(1, Math.round(vw * k)), h = Math.max(1, Math.round(vh * k));
    try {
      const c = v.lumaCanvas || (v.lumaCanvas = document.createElement('canvas'));
      if (c.width !== w) c.width = w;
      if (c.height !== h) c.height = h;
      const ctx = c.getContext('2d', { willReadFrequently: true });
      if (!ctx) return;
      ctx.drawImage(el, 0, 0, w, h);
      const px = ctx.getImageData(0, 0, w, h).data, data = new Uint8Array(w * h);
      for (let i = 0, p = 0; i < data.length; i++, p += 4) data[i] = (77 * px[p] + 150 * px[p + 1] + 29 * px[p + 2]) >> 8;
      v.luma = { data, w, h };
    } catch { return; }
    v.lumaAsk = null;
    H.requestFrame();
  }
  // the camera asked for (again): the one shown before let go first
  function camStart(id, v) {
    const gen = ++v.camGen;
    camStop(v);
    v.state = 0;
    v.info[3] = v.info[4] = v.info[6] = v.info[7] = 0;
    v.mirrored = v.front;
    camMirror(v);
    stood(id);
    const nav = hostWin.navigator || (typeof navigator !== 'undefined' ? navigator : null);
    const md = nav ? nav.mediaDevices : null;
    // (a page that may not ask: not a secure context, no getUserMedia)
    if (hostWin.isSecureContext === false || !md || typeof md.getUserMedia !== 'function') {
      camFail(id, v, CAM_UNAVAILABLE);
      return;
    }
    const ask = (c) => {
      try { return Promise.resolve(md.getUserMedia(c)); } catch (err) { return Promise.reject(err); }
    };
    ask({ video: { facingMode: v.front ? 'user' : 'environment' }, audio: false }).catch((err) => {
      // (no camera facing that way: any camera there is, else the second refusal's word)
      if (camLive(id, v, gen) && err && (err.name === 'OverconstrainedError' || err.name === 'ConstraintNotSatisfiedError')) {
        return ask({ video: true, audio: false });
      }
      throw err;
    }).then((stream) => {
      if (!camLive(id, v, gen)) { camTracksStop(stream); return; }
      v.stream = stream;
      try {
        for (const tr of stream.getTracks()) {
          tr.addEventListener?.('ended', () => { if (camLive(id, v, gen) && v.stream === stream) camFail(id, v, CAM_UNAVAILABLE); });
        }
      } catch (_) {}
      // (facingMode is only a wish, and any camera there is was taken where none faced as asked: mirrored as the one
      // got faces, as its track says; as asked where it says nothing)
      let facing;
      try { facing = stream.getVideoTracks?.()[0]?.getSettings?.()?.facingMode; } catch (_) { facing = undefined; }
      v.mirrored = facing === 'user' ? true : facing === 'environment' ? false : v.front;
      v.info[7] = v.mirrored ? 1 : -1;
      camMirror(v);
      v.el.srcObject = stream;
      // (one that will not play shows nothing: let go, the camera not to be had; a late refusal of a stream let go
      // since touches nothing of the one shown now)
      const unplayable = () => { if (camLive(id, v, gen) && v.stream === stream) camFail(id, v, CAM_UNAVAILABLE); };
      let played;
      try { played = v.el.play?.(); } catch (_) { unplayable(); return; }
      if (played && typeof played.catch === 'function') played.catch(unplayable);
      stood(id);
    }, (err) => {
      if (camLive(id, v, gen)) camFail(id, v, camCode(err));
    });
  }

  let nextZ = 0;  // the z-index the next view raised takes (view_tell 5); one opened goes over those before it
  let nextView = 0, viewLayer = null;
  function layer() {
    if (!viewLayer) {
      viewLayer = doc.createElement('div');
      // over the page's own ground, under the canvas (both positioned: the body's ground would cover a layer below 0)
      viewLayer.style.cssText = 'position:fixed;inset:0;pointer-events:none;z-index:0';
      doc.body.insertBefore(viewLayer, doc.body.firstChild);
      const cv = canvas || doc.getElementById('c');
      if (cv && cv.style) cv.style.zIndex = '1';
    }
    return viewLayer;
  }
  const info = (v) => v.info || (v.info = [-1, 0, 0, 0, 0, 0, 0, 0]);
  // first in a page's frame: invarHost.post to this window, and the scripts this window sends run
  const PAGE_BRIDGE = '<script>window.invarHost={post:function(t){parent.postMessage({invarSaid:String(t)},"*")}};' +
    'addEventListener("message",function(e){if(e.source===parent&&e.data&&typeof e.data.invarScript==="string")(0,eval)(e.data.invarScript)});</script>';
  const runScripts = (v) => {
    if (!v.there || !v.el.contentWindow) return;
    for (const js of v.scripts) v.el.contentWindow.postMessage({ invarScript: js }, '*');
    v.scripts = [];
  };
  // what a page's frame says, from that frame only (no other window may speak for it); heard on the page and on each
  // window beside it, whose frames say it to their own (slotPage)
  const pageSaid = (e) => {
    if (!e.data || typeof e.data.invarSaid !== 'string') return;
    for (const v of views.values()) {
      if (v.kind !== 2 || e.source !== v.el.contentWindow) continue;
      v.said.push(JSON.stringify({ said: e.data.invarSaid }));
      v.there = true;
      runScripts(v);
      H.requestFrame();
    }
  };
  window.addEventListener('message', pageSaid);
  // ---- a site's frame ----
  // (the messages a site's frame and this host trade: `<the app's site name>-preview-…`, @hostapi.set_site_name)
  const preview = (name) => `${H.siteName || 'mbui'}-preview-${name}`;
  const fromFrame = (type) => type.startsWith(preview(''));
  const siteSay = (v, said) => { v.said.push(JSON.stringify(said)); H.requestFrame(); };
  const siteSays = (v, words) => { if (v.bridged !== false) siteSay(v, { said: JSON.stringify(words) }); };
  const toBase64 = (b) => { let s = ''; for (let i = 0; i < b.length; i += 8192) s += String.fromCharCode.apply(null, b.subarray(i, i + 8192)); return btoa(s); };
  const fromBase64 = (t) => Uint8Array.from(atob(t), (c) => c.charCodeAt(0));
  // What the frame's port says: a request of the site's page, one it gave up, its WebSockets. A socket is the app's as
  // a page's own script would say it (invarHost.post); no request is `page`: the frame's service worker puts what a page
  // needs first in it, the app has nothing to add. A request waits for its head as a browser's does (no `late`, no
  // `slow`: this host keeps nothing of an answer to read too slowly).
  const siteAsked = (v, m) => {
    if (m.type === 'cancel') { v.bodies.delete(m.id); siteSay(v, { gone: m.id }); }
    else if (m.type === 'socket') siteSays(v, { p: 'open', sid: m.sid, path: m.path, protocols: [].concat(m.protocols ?? []).join(', ') });
    else if (m.type === 'socket-send') {
      if (m.close) siteSays(v, { p: 'close', sid: m.sid, code: m.close[0], reason: m.close[1] || '' });
      else if (typeof m.text === 'string') siteSays(v, { p: 'send', sid: m.sid, text: m.text });
      else if (m.binary) siteSays(v, { p: 'sendBinary', sid: m.sid, b64: toBase64(new Uint8Array(m.binary)) });
    } else if (typeof m.id === 'number') {
      if (m.body) v.bodies.set(m.id, m.body);
      siteSay(v, { req: m.id, method: m.method, path: m.path, headers: m.headers || [], page: false });
    }
  };
  const sitePost = (v, m, transfer) => { if (v.port) v.port.postMessage(m, transfer || []); };
  const siteNav = (v, action, path) => { if (v.el.contentWindow) v.el.contentWindow.postMessage({ type: preview('nav'), action, path }, v.origin); };
  const siteSaid = (e) => {
    if (typeof e.data?.type !== 'string' || !fromFrame(e.data.type)) return;
    for (const v of views.values()) {
      if (v.kind !== 3 || e.source !== v.el.contentWindow || e.origin !== v.origin || e.data.nonce !== v.nonce) continue;
      const name = e.data.type.slice(preview('').length);
      if (name === 'ready' && !v.port) {
        const { port1, port2 } = new MessageChannel();
        v.port = port1;
        port1.onmessage = (m) => siteAsked(v, m.data);
        e.source.postMessage({ type: preview('port'), streams: true }, v.origin, [port2]);
      } else if (name === 'at') {
        Object.assign(v.at, { path: e.data.path, back: !!e.data.back, forward: !!e.data.forward, loading: false });
        v.at = { ...v.at };
        H.requestFrame();
      }
    }
  };
  window.addEventListener('message', siteSaid);
  // Where a press goes: the canvas lies over every view, so while a site is seen it takes none: they go to what is under
  // it (`under`, behind the views: every press where no view takes it, and every press's capture, as it stays) and,
  // over it, to one box for each rect the app says takes a press over a site (view_tell 4). Not by the canvas cut away
  // (clip-path) where a site is: a press goes through that, Chromium's scrolling does not (a finger or a wheel on the
  // site moves nothing); `pointer-events` both go by.
  // (each window's own, of the sites it shows: winSave; placeSitePresses for the window in place, siteFor another's)
  let under = null;
  let coverBoxes = [];
  const siteTakes = (v) => v.kind === 3 && v.seen && v.touch !== 'through';
  const placeSitePresses = () => {
    // (before H.run there is no canvas nor input to route yet: H.run places them once it has both)
    if (!canvas || !takePresses) return;
    const sites = [...views.values()].filter((v) => (v.wid || 0) === winActive && siteTakes(v));
    canvas.style.pointerEvents = sites.length ? 'none' : '';
    if (sites.length && !under) {
      under = doc.createElement('div');
      under.style.cssText = 'position:fixed;inset:0;z-index:0;touch-action:none';
      doc.body.insertBefore(under, layer());
      takePresses(under);
    }
    const covers = sites.flatMap((v) => v.covers);
    while (coverBoxes.length > covers.length) coverBoxes.pop().remove();
    covers.forEach(([x0, y0, x1, y1], i) => {
      if (!coverBoxes[i]) {
        coverBoxes[i] = doc.createElement('div');
        coverBoxes[i].style.cssText = 'position:fixed;z-index:2;touch-action:none';
        doc.body.appendChild(coverBoxes[i]);
        takePresses(coverBoxes[i]);
      }
      Object.assign(coverBoxes[i].style, { left: x0 + 'px', top: y0 + 'px', width: x1 - x0 + 'px', height: y1 - y0 + 'px' });
    });
  };
  // the presses round the sites of window `wid` placed again (where it is open)
  const siteFor = (wid) => { if (wid === 0 || liveSlot(wid)) inWin(wid, placeSitePresses); };
  H.viewSiteNext = (id) => {
    const v = views.get(id);
    return v && v.said && v.said.length ? v.said.shift() : '';
  };
  H.viewSiteBody = (id, req) => {
    const v = views.get(id);
    const body = v && v.bodies && v.bodies.get(req);
    if (body) v.bodies.delete(req);
    return body || new Uint8Array(0);
  };
  H.viewSiteHead = (id, req, status, headers) => {
    const v = views.get(id);
    if (!v || v.kind !== 3) return;
    sitePost(v, { id: req, head: { status, headers: JSON.parse(headers) } });
  };
  H.viewSiteChunk = (id, req, data) => {
    const v = views.get(id);
    if (!v || v.kind !== 3) return;
    const chunk = new Uint8Array(data);
    sitePost(v, { id: req, chunk }, [chunk.buffer]);
  };
  H.viewSiteEnd = (id, req, error) => {
    const v = views.get(id);
    if (!v || v.kind !== 3) return;
    sitePost(v, error ? { id: req, error } : { id: req, end: true });
  };
  // how a site stands, once as it changes
  H.viewSiteState = (id) => {
    const v = views.get(id);
    if (!v || v.kind !== 3 || v.atSaid === v.at) return '';
    v.atSaid = v.at;
    return JSON.stringify(v.at);
  };
  H.viewSiteLoad = (id, path) => {
    const v = views.get(id);
    if (v && v.kind === 3) siteNav(v, 'go', path);
  };
  H.viewTell = (id, what, text) => {
    const v = views.get(id);
    // raised over all the others (the app paints it after them): by z-index, as moving an iframe in the page loads it
    // again
    if (v && what === 5) { v.clip.style.zIndex = String(++nextZ); return; }
    if (v && v.kind === 3) {
      if (what === 2) {
        v.touch = text.split(' ')[0];
        v.el.style.pointerEvents = v.touch === 'through' ? 'none' : 'auto';
        siteFor(v.wid || 0);
      }
      else if (what === 4) {
        const n = text ? text.split(' ').map(Number) : [];
        v.covers = [];
        for (let i = 0; i + 3 < n.length; i += 4) v.covers.push(n.slice(i, i + 4));
        siteFor(v.wid || 0);
      } else if (what === 7) {
        // what a socket did, on to the frame (NativeView::tell_frame): [sid, what, …]
        const [sid, kind, a, b, c] = JSON.parse(text);
        if (kind === 'open') sitePost(v, { type: 'socket-open', sid, protocol: a });
        else if (kind === 'text') sitePost(v, { type: 'socket-message', sid, text: a });
        else if (kind === 'binary') { const binary = fromBase64(a); sitePost(v, { type: 'socket-message', sid, binary }, [binary.buffer]); }
        else if (kind === 'close') sitePost(v, { type: 'socket-close', sid, code: a, reason: b, failed: c });
      }
      return;
    }
    if (!v || v.kind !== 2) return;
    if (what === 1) { v.scripts.push(text); runScripts(v); }
  };
  // a view ready (or failed) told to the app, once; not once it is closed (the app let it go)
  const ready = (id, v, state) => {
    if (v.ready || !views.has(id)) return;
    v.ready = true;
    tell(OUTSIDE_VIEW, id, state);
  };
  H.viewOpen = (kind, arg) => {
    // (a browser's view of the open web, kind 5: none here. An <iframe> of another site is refused by most of them
    // (X-Frame-Options, CSP frame-ancestors) and tells the app nothing of where it is, its title or its history (another
    // origin's): no view, so the app knows it cannot show one (NativeView::here false) rather than showing a blank frame)
    if (kind !== 1 && kind !== 2 && kind !== 6 && !(kind === 3 && H.siteFrame)) return 0;
    // (a camera's: the front one or the back one, anything else refused)
    if (kind === 6 && arg !== 'front' && arg !== 'back') return 0;
    // (a site's settings past its start and a line break, ui's NativeView::site: `media_ask` and `bridged` true or
    // false, read whole or refused as every host reads them; none asked of the app here: its frame, another origin's,
    // is given no camera or microphone, every request denied by the browser itself)
    let siteBridged = true;
    if (kind === 3 && arg.indexOf('\n') >= 0) {
      const nl = arg.indexOf('\n');
      const rest = arg.slice(nl + 1);
      let o = null;
      try { o = /[\u0000-\u001f\u007f]/.test(rest) ? null : JSON.parse(rest); } catch (e) { o = null; }
      const ok = o !== null && typeof o === 'object' && !Array.isArray(o) &&
        Object.keys(o).every((k) => k === 'media_ask' || k === 'bridged') &&
        (!('media_ask' in o) || typeof o.media_ask === 'boolean') &&
        (!('bridged' in o) || typeof o.bridged === 'boolean');
      if (ok && o.bridged === false) siteBridged = false;
      arg = arg.slice(0, nl);
      if (!ok || /[\r\u0000]/.test(arg)) return 0;
    }
    const id = ++nextView;
    // (in the window in place: its own document's, under its canvas)
    const mk = (tag) => (doc || document).createElement(tag);
    const clip = mk('div');
    clip.style.cssText = 'position:absolute;overflow:hidden;display:none;background:' + (kind === 1 || kind === 6 ? '#000' : '#fff');
    const v = { kind, clip, wid: winActive, state: 0, reads: [], waiting: new Map(), nextRead: 0, parts: [], have: 0, total: -1 };
    info(v);
    if (kind === 1) {
      const el = mk('video');
      el.playsInline = true;
      for (const event of ['loadeddata', 'seeked', 'emptied', 'error', 'resize']) {
        el.addEventListener(event, () => videoChanged(v));
      }
      el.style.cssText = 'position:absolute;object-fit:fill';
      el.addEventListener('loadedmetadata', () => {
        v.state = 1;
        v.info[0] = el.duration * 1000;
        v.info[3] = el.videoWidth;
        v.info[4] = el.videoHeight;
        stood(id);
      });
      // its first frame can be shown: ready for the app
      el.addEventListener('loadeddata', () => { v.info[6] = 1; ready(id, v, 1); stood(id); });
      el.addEventListener('error', () => {
        if (v.state < 0) return; // a failed read was already reported, before the media element heard of it
        // A source or decode error can mean either an unsupported format or a damaged file.
        v.state = el.error?.code === 4 || el.error?.code === 3 ? -4 : -1;
        ready(id, v, -1);
        stood(id);
      });
      // how it stands told as it changes: as it plays, waits, stops, jumps, has more; and each frame of its picture
      // shown as it plays (a sound's: each of the page's frames)
      for (const e of ['play', 'playing', 'waiting', 'pause', 'stalled', 'canplay', 'ended', 'seeking',
        'progress', 'durationchange', 'ratechange']) el.addEventListener(e, () => stood(id));
      el.addEventListener('seeked', () => {
        if (v.pendingSeek !== null) {
          const p = v.pendingSeek;
          v.pendingSeek = null;
          const t = Math.max(0, p.ms / 1000);
          if (p.near && typeof el.fastSeek === 'function') el.fastSeek(t);
          else el.currentTime = t;
        }
        stood(id);
      });
      followFrames(id, v, el);
      v.el = el;
      v.type = arg;
      v.scrubbing = false;
      v.pendingSeek = null;
      // the whole file read through the app, a part at a time, then played
      // (the player waits on the app's bytes now: not the host's work until they come)
      v.ask = (offset) => {
        const r = { id: ++v.nextRead, offset, length: 4 << 20 };
        v.reads.push(r);
        v.waiting.set(r.id, r);
        if (!v.ready) tell(OUTSIDE_VIEW, id, 0);
        H.requestFrame();
      };
      v.ask(0);
    } else if (kind === 6) {
      const el = mk('video');
      el.muted = true;
      el.playsInline = true;
      el.autoplay = true;
      el.setAttribute('muted', '');
      el.setAttribute('playsinline', '');
      // (its own proportions kept, covering its rect, centred: as ui's camera_cover_uv samples it)
      el.style.cssText = 'position:absolute;object-fit:cover';
      for (const event of ['loadeddata', 'emptied', 'resize']) el.addEventListener(event, () => videoChanged(v));
      v.id = id;
      // (its picture failing to play: the camera let go, none to be had)
      el.addEventListener('error', () => { if (v.stream && views.get(id) === v) camFail(id, v, CAM_UNAVAILABLE); });
      const sized = () => {
        if (!v.stream || !el.videoWidth || !el.videoHeight) return;
        v.info[3] = el.videoWidth;
        v.info[4] = el.videoHeight;
        stood(id);
      };
      el.addEventListener('loadedmetadata', sized);
      el.addEventListener('resize', sized);
      // its first frame can be shown (as it has loaded it, or plays, whichever a browser says first): showing the camera
      const shows = () => {
        if (!v.stream || el.error || v.state === 1) return;
        if (!(el.readyState >= 2) || !(el.videoWidth > 0) || !(el.videoHeight > 0)) return;
        v.state = 1;
        v.info[3] = el.videoWidth;
        v.info[4] = el.videoHeight;
        v.info[6] = 1;
        ready(id, v, 1);
        stood(id);
      };
      el.addEventListener('loadeddata', shows);
      el.addEventListener('playing', shows);
      followFrames(id, v, el);
      v.el = el;
      v.front = arg === 'front';
      v.mirrored = v.front;
      v.camGen = 0;
      v.stream = null;
    } else if (kind === 3) {
      const el = mk('iframe');
      el.style.cssText = 'position:absolute;border:0;background:#fff;pointer-events:auto;transform-origin:0 0';
      const frame = new URL(H.siteFrame, location.href);
      v.origin = frame.origin;
      v.bridged = siteBridged;
      v.nonce = crypto.randomUUID();
      v.said = [];
      v.bodies = new Map();
      v.covers = [];
      v.scale = 1;
      v.at = { path: arg, back: false, forward: false, loading: true, title: '', cookies: false, frame: true };
      frame.searchParams.set('n', v.nonce);
      frame.searchParams.set('path', arg);
      el.src = frame.href;
      el.addEventListener('load', () => { v.state = 1; v.info[6] = 1; ready(id, v, 1); stood(id); });
      el.addEventListener('error', () => { v.state = -1; ready(id, v, -1); stood(id); });
      v.el = el;
    } else {
      const el = mk('iframe');
      el.setAttribute('sandbox', 'allow-scripts');
      el.style.cssText = 'position:absolute;border:0;background:#fff';
      // loaded: what a screenshot shows of it is the page itself (in the page's own picture)
      el.addEventListener('load', () => { v.state = 1; v.info[6] = 1; ready(id, v, 1); v.there = true; runScripts(v); stood(id); });
      el.addEventListener('error', () => { v.state = -1; ready(id, v, -1); stood(id); });
      // its way to the app (invarHost.post, as the other hosts' pages have it) and the app's scripts run in it: messages
      // between this window and the frame's own, each side taking only the other's
      v.said = [];
      v.scripts = [];
      v.there = false;
      el.srcdoc = PAGE_BRIDGE + arg;
      v.info[5] = new TextEncoder().encode(arg).length;
      v.el = el;
    }
    clip.appendChild(v.el);
    clip.style.zIndex = String(++nextZ);
    // (the layer and document it is in: viewPlace moves it where another window places it)
    v.layer = layer();
    v.doc = doc;
    v.layer.appendChild(clip);
    views.set(id, v);
    if (kind === 6) camStart(id, v);
    return id;
  };
  H.viewPlace = (id, x, y, w, h, cx0, cy0, cx1, cy1, shown, r0 = 0, r1 = 0, r2 = 0, r3 = 0) => {
    const v = views.get(id);
    if (!v) return;
    // Placed in another window than it was (a view the app keeps, taken from one window to another: ui's native.pion):
    // moved to this one's layer. Into another document its frame loads again: a site's from where it was (its port
    // made again as it says it is ready), a page's scripts run again once it is there.
    const here = layer();
    if (v.layer !== here) {
      const from = v.wid || 0;
      if (isVideo(v)) freeVideoPicture(v);
      v.wid = winActive;
      v.layer = here;
      if (v.doc !== doc) {
        v.doc = doc;
        if (v.kind === 3) {
          if (v.port) { v.port.close(); v.port = null; }
          try {
            const u = new URL(v.el.src, location.href);
            u.searchParams.set('path', (v.at && v.at.path) || '/');
            v.el.src = u.href;
          } catch (e) { /* its address as it was */ }
        } else if (v.kind === 2) v.there = false;
      }
      here.appendChild(v.clip);
      if (from !== winActive) siteFor(from);
    }
    if (isVideo(v) && !shown && v.inPicture) videoChanged(v);
    Object.assign(v.clip.style, { left: cx0 + 'px', top: cy0 + 'px', width: Math.max(0, cx1 - cx0) + 'px',
      height: Math.max(0, cy1 - cy0) + 'px', display: shown ? 'block' : 'none' });
    // (its corners round, each its own (top left, then round it), as the hole the app paints for it, but cut a little
    // inside that hole's curve: wherever the hole lets any of the element through (its antialiased edge too) the element
    // is there whole, so the page's ground under it never shows between the two. Not to the hole's own curve: two
    // edges antialiased each on its own over the same pixels let a quarter of what is under both through, a grey seam
    // on a dark picture. So a circle (all CSS has) inside the corner (mb_sd_box: smooth, or circular where the radius is
    // negative), a device pixel and a half from it: the element's edge whole before the hole's starts.)
    const cap = Math.max(0, Math.min(w, h) / 2), gap = 1.5 / (dpr || 1);
    const inside = (k) => {
      const r = Math.min(Math.abs(k), cap);
      if (!(r > 0)) return 0;
      // (how smooth it is: mb_smoothness, and the curve |x|^n + |y|^n = R^n about its centre: corner.sl)
      const sm = k < 0 ? 0 : Math.min(Math.max((cap - r) / (0.25 * r), 0), 1);
      const n = 2 + 0.8284271247461903 * sm, R = Math.min(r * (1 + 0.25 * sm), cap);
      // a circle the gap inside the curve where it is furthest into the corner (its diagonal: the curve sqrt 2 R
      // (1 - 2^(-1/n)) from the box's corner, a circle of r' (sqrt 2 - 1) r'; 0.5% spare, the most the curve is further
      // in elsewhere: 0.05%), and drawn in by the gap where the two near the edge (1.5 sqrt(gap / r) of r): held to the
      // exact curve over smoothness 0 to 1, radii 2 to 1000 and 1x to 4x, never nearer it than the gap
      const diag = (Math.SQRT2 * R * (1 - 2 ** (-1 / n)) * 0.995 - gap) / (Math.SQRT2 - 1);
      return Math.max(0, Math.min(diag, r * (1 - 1.5 * Math.sqrt(gap / r))));
    };
    const rs = [r0, r1, r2, r3].map(inside), round = rs.some((k) => k > 0);
    // (a mirrored camera's element turned about its middle: each corner where its mirror image shows)
    if (v.kind === 6 && v.mirrored) rs.splice(0, 4, rs[1], rs[0], rs[3], rs[2]);
    // (a site laid out at its rect over its scale and drawn at it: view_control 8)
    const k = v.scale || 1;
    Object.assign(v.el.style, { left: x - cx0 + 'px', top: y - cy0 + 'px', width: w / k + 'px', height: h / k + 'px',
      borderRadius: round ? rs.map((r) => r / k + 'px').join(' ') : '', overflow: round ? 'hidden' : '' });
    // (where it was placed kept, to place it again as its scale or its facing changes: view_control 8, 30)
    if (v.kind === 3 || v.kind === 6) v.placed = [x, y, w, h, cx0, cy0, cx1, cy1, shown, r0, r1, r2, r3];
    if (v.kind === 3) {
      v.el.style.transform = k === 1 ? '' : `scale(${k})`;
      v.seen = shown && cx1 > cx0 && cy1 > cy0 ? [cx0, cy0, cx1, cy1] : null;
      placeSitePresses();
    }
    // where it is now, in device pixels, as the page laid it out (scripts/host_contract.sh web views: against VIEWTOLD)
    if (shown && H.log && H.env('INVAR_DRAW_LOG') === '1') {
      const d = dpr || 1, r = v.el.getBoundingClientRect(), k = v.clip.getBoundingClientRect();
      const cv = canvas || (doc || document).querySelector('canvas');
      const o = cv ? cv.getBoundingClientRect() : { left: 0, top: 0 };
      const f = (n) => n.toFixed(4);
      // (its corners as the page has them, each)
      const cs = (hostWin.getComputedStyle ? hostWin : window).getComputedStyle(v.el);
      const said = ['borderTopLeftRadius', 'borderTopRightRadius', 'borderBottomRightRadius', 'borderBottomLeftRadius']
        .map((k) => parseFloat(cs[k]) || 0);
      H.log(`VIEWAT ${id} ${f((r.left - o.left) * d)} ${f((r.top - o.top) * d)} ${f(r.width * d)} ${f(r.height * d)} ` +
        `${f((k.left - o.left) * d)} ${f((k.top - o.top) * d)} ${f((k.right - o.left) * d)} ${f((k.bottom - o.top) * d)} ` +
        `${f(Math.max(...said) * d)} ${said.map((k) => f(k * d)).join(' ')}`);
    }
  };
  H.viewClose = (id) => {
    const v = views.get(id);
    if (!v) return;
    views.delete(id);
    dropGrab(v);
    if (v.kind === 1) {
      stopFrames(v);
      freeVideoPicture(v);
      v.el.pause();
      if (v.url) URL.revokeObjectURL(v.url);
    }
    // (a camera let go at once; an ask still out answered into nothing: camStart)
    if (v.kind === 6) {
      v.camGen++;
      camStop(v);
    }
    if (v.kind === 3 && v.port) v.port.close();
    v.clip.remove();
    siteFor(v.wid || 0);
  };
  H.viewControl = (id, op, value) => {
    const v = views.get(id);
    if (v && v.kind === 3) {
      if (op === 5) siteNav(v, 'back');
      else if (op === 6) siteNav(v, 'forward');
      else if (op === 7) siteNav(v, 'reload');
      else if (op === 8 && value > 0 && value !== v.scale) {
        v.scale = value;
        if (v.placed) H.viewPlace(id, ...v.placed);
      }
      return;
    }
    if (v && v.kind === 6) {
      // (turned to its front camera or its back one: the one it shows let go, the other asked for)
      if (op === 30) {
        const front = value > 0;
        if (front !== v.front) {
          v.front = front;
          // (its corners turned with it where it stands still too: camMirror places it again)
          camStart(id, v);
        }
        return;
      }
      // (a frame of its brightness, of the camera it shows now: one ready and not taken let go of. None of a camera that
      // failed: nothing would answer it)
      if (op === 31) {
        v.luma = null;
        v.lumaAsk = v.state < 0 ? null : { max: value > 0 ? Math.min(0x7fffffff, Math.max(1, Math.floor(value))) : 0, gen: v.camGen };
        return;
      }
      if (op !== 21 && op !== 22 && op !== 23) return;
    } else if (!v || v.kind !== 1) return;
    const doSeek = (ms, near) => {
      const t = Math.max(0, ms / 1000);
      if (near && typeof v.el.fastSeek === 'function') v.el.fastSeek(t);
      else v.el.currentTime = t;
    };
    if (op === 1) { v.pendingSeek = null; v.el.play().catch(() => {}); }
    else if (op === 2) { v.pendingSeek = null; v.el.pause(); }
    else if (op === 9) {
      v.scrubbing = value > 0;
      if (!v.scrubbing && v.pendingSeek !== null && !v.el.seeking) {
        const p = v.pendingSeek;
        v.pendingSeek = null;
        doSeek(p.ms, p.near);
      }
    }
    else if (op === 3 || op === 11) {
      const near = op === 11;
      // while a finger is on it every seek waits for the one going, the last asked taken up once it is there: one
      // asked while another is going restarts the browser's from its key frame, and a finger never still would show
      // none (#7875 sent a finger's seeks exact)
      if (v.scrubbing && v.el.seeking) {
        v.pendingSeek = { ms: value, near };
      } else {
        v.pendingSeek = null;
        doSeek(value, near);
      }
    }
    else if (op === 4) v.el.playbackRate = value;
    // how loud, 0 to 1 (NativeView::volume)
    else if (op === 10) v.el.volume = Math.max(0, Math.min(1, value));
    else if (op === 21) {
      dropGrab(v);
      grabbed(id, v, captureVideoPng(v));
    }
    else if (op === 22) grabShown(id, v, value);
    else if (op === 23) dropGrab(v);
  };
  // What a grab of `v` came to: its bytes, none where it could not be had; the app told of each (not by `tell`, which
  // tells an id once), but of none given up, asked again or closed before it is.
  function grabbed(id, v, bytes) {
    v.still = bytes && bytes.length ? bytes : null;
    v.grab = v.still ? '2' : '-1';
    const gen = v.grabGen, state = v.still ? 1 : -1;
    queueMicrotask(() => { if (!stopped && outside && views.get(id) === v && v.grabGen === gen) outside(OUTSIDE_GRAB, id, state); });
  }
  // No grab of `v` going any more, nor one waiting to be read: what is still being encoded is told to no one.
  function dropGrab(v) {
    v.grabGen = (v.grabGen || 0) + 1;
    v.grab = undefined;
    v.still = null;
  }
  // The frame `v` shows now, at most `side` pixels on its longer side (all of them where that says nothing), as a JPEG
  // (NativeView::grab_shown): drawn at once, encoded off the page's own work, told once it is there.
  function grabShown(id, v, side) {
    dropGrab(v);
    const gen = v.grabGen;
    const done = (bytes) => { if (!stopped && views.get(id) === v && v.grabGen === gen) grabbed(id, v, bytes); };
    const none = () => done(null);
    try {
      const c = videoCanvas(v, side);
      if (!c) { none(); return; }
      // (one whose picture another origin keeps to itself throws here)
      c.toBlob((blob) => {
        if (blob) blob.arrayBuffer().then((b) => done(new Uint8Array(b))).catch(none);
        else none();
      }, 'image/jpeg', 0.9);
    } catch {
      none();
    }
  }
  H.viewText = (id, what) => {
    const v = views.get(id);
    if (!v || what !== 2 || v.grab === undefined) return '';
    const g = v.grab;
    v.grab = undefined;
    return g;
  };
  H.viewStill = (id) => {
    const v = views.get(id);
    if (v && v.still) {
      const png = v.still;
      v.still = null;
      return png;
    }
    return captureVideoPng(v);
  };
  // A camera's frame of brightness, taken once: null while none is ready.
  H.viewLuma = (id) => {
    const v = views.get(id);
    const got = (v && v.luma) || null;
    if (got) v.luma = null;
    return got;
  };
  // The frame `v` shows now on a canvas of its own, at most `side` pixels on its longer side (0: all of them); null
  // where it shows none.
  function videoCanvas(v, side) {
    if (!v || !v.el || typeof document === 'undefined') return null;
    const el = v.el;
    const tag = (el.tagName || '').toUpperCase();
    if (tag !== 'VIDEO' && tag !== 'CANVAS') return null;
    if (tag === 'VIDEO' && typeof el.readyState === 'number' && el.readyState < 2) return null;
    const fullW = tag === 'VIDEO' ? (el.videoWidth | 0) : (el.width | 0);
    const fullH = tag === 'VIDEO' ? (el.videoHeight | 0) : (el.height | 0);
    if (fullW <= 0 || fullH <= 0) return null;
    const k = side > 0 ? Math.min(1, side / Math.max(fullW, fullH)) : 1;
    const w = Math.max(1, Math.round(fullW * k));
    const h = Math.max(1, Math.round(fullH * k));
    const c = document.createElement('canvas');
    c.width = w;
    c.height = h;
    const ctx = c.getContext('2d');
    if (!ctx) return null;
    // (a front camera's frame as it shows: mirrored)
    if (v.kind === 6 && v.mirrored) {
      ctx.translate(w, 0);
      ctx.scale(-1, 1);
    }
    ctx.drawImage(el, 0, 0, w, h);
    return c;
  }
  function captureVideoPng(v) {
    try {
      const c = videoCanvas(v, 0);
      if (!c) return new Uint8Array(0);
      const url = c.toDataURL('image/png');
      const idx = url.indexOf(',');
      if (idx < 0) return new Uint8Array(0);
      const bin = atob(url.slice(idx + 1));
      const out = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
      return out;
    } catch {
      return new Uint8Array(0);
    }
  }
  H.viewInfo = (id, out) => {
    const v = views.get(id);
    if (!v) return -1;
    if (v.kind === 1) {
      v.info[1] = v.el.currentTime * 1000;
      v.info[2] = v.el.paused || v.el.ended ? 0 : 1;
      // waiting for what it needs to go on playing
      v.info[7] = v.info[2] && v.el.readyState < 3 ? 1 : 0;
      // how far on it has what it needs: the end of the buffered range the playhead is in; whether it played to its end
      const b = v.el.buffered, t = v.el.currentTime;
      v.info[8] = 0;
      for (let i = 0; i < b.length; i++) if (b.start(i) <= t + 0.001) v.info[8] = Math.max(v.info[8], b.end(i) * 1000);
      v.info[9] = v.el.ended ? 1 : 0;
    }
    for (let i = 0; i < 10; i++) out[i] = v.info[i] || 0;
    return v.state;
  };
  // How view `id` stands (viewInfo) may have changed: the app told where it did (OUTSIDE_STOOD, ui's
  // outside_stood), which reads it then, not each frame. Told only where something did.
  const stoodNow = new Float64Array(10);
  function stood(id) {
    const v = views.get(id);
    if (!v) return;
    const st = H.viewInfo(id, stoodNow);
    if (v.stoodSaid && st === v.stoodState && v.stoodSaid.every((x, i) => x === stoodNow[i])) return;
    v.stoodState = st;
    v.stoodSaid = Array.from(stoodNow);
    tell(OUTSIDE_STOOD, id, 0);
  }
  H.viewReadNext = (id, out) => {
    const v = views.get(id);
    const r = v && v.reads.shift();
    if (!r) return 0;
    out[0] = r.offset;
    out[1] = r.length;
    return r.id;
  };
  // a read's bytes as they come (more: more of it comes), the next read asked after its last answer
  H.viewReadAnswer = (id, req, data, total, more) => {
    const v = views.get(id);
    const r = v && v.waiting.get(req);
    if (!r) return;
    if (!more || total === -2) v.waiting.delete(req);
    if (total === -2) { v.state = -1; ready(id, v, -1); stood(id); return; }
    const part = new Uint8Array(data);
    v.parts.push(part);
    v.have += part.length;
    r.got = (r.got || 0) + part.length;
    v.info[5] = v.have;
    stood(id);
    if (total >= 0) v.total = total;
    if (more) return;
    if (r.got > 0 && (v.total < 0 || v.have < v.total)) return v.ask(v.have);
    v.videoDenied = false;
    v.url = URL.createObjectURL(new Blob(v.parts, { type: v.type }));
    // (the Blob holds the bytes now: the parts let go of, not kept twice)
    v.parts.length = 0;
    v.el.src = v.url;
  };

  // ---- images ----
  // Decoded by the browser off the main thread (createImageBitmap, which
  // also applies the EXIF orientation), scaled to the size asked for, kept
  // as premultiplied textures. SVG, which createImageBitmap does not decode
  // from a Blob, goes through an <img> drawn into a canvas of the size asked
  // for (decodeViaImage), as does whatever createImageBitmap refuses.
  const images = new Map();
  let nextImage = 0;
  function parseRawPremul(bytes) {
    if (!ArrayBuffer.isView(bytes) || bytes.byteLength < 8) return null;
    const u8 = bytes instanceof Uint8Array
      ? bytes
      : new Uint8Array(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    if (
      u8[0] !== 0x4d || u8[1] !== 0x42 || u8[2] !== 0x52 || u8[3] !== 0x41 ||
      u8[4] !== 0x57 || u8[5] !== 0x50 || u8[6] !== 0x52 || u8[7] !== 0x45
    ) {
      return null;
    }
    if (u8.byteLength < 16) return { ok: false };
    const dv = new DataView(u8.buffer, u8.byteOffset, 16);
    const w = dv.getUint32(8, true);
    const h = dv.getUint32(12, true);
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || w * h * 4 !== u8.byteLength - 16) {
      return { ok: false };
    }
    return { ok: true, w, h, pixels: new Uint8Array(u8.buffer, u8.byteOffset + 16, w * h * 4) };
  }
  function downscaleRawPremulRows(src, sw, sh, out, dw, dh, yStart, yEnd) {
    // Exact integer-weight box / area averaging (Fant filter) matching native raw_premul.h.
    const totalW = sw * sh;
    const den = totalW * 2;
    for (let y = yStart; y < yEnd; y++) {
      const sy0 = y * sh;
      const sy1 = (y + 1) * sh;
      const iy0 = Math.floor(sy0 / dh);
      const iy1 = Math.floor((sy1 - 1) / dh);
      const dstRow = y * dw * 4;
      for (let x = 0; x < dw; x++) {
        const sx0 = x * sw;
        const sx1 = (x + 1) * sw;
        const ix0 = Math.floor(sx0 / dw);
        const ix1 = Math.floor((sx1 - 1) / dw);
        const wx0 = ix0 === ix1 ? sw : ((ix0 + 1) * dw - sx0);
        const wx1 = ix0 === ix1 ? 0 : (sx1 - ix1 * dw);
        let sr = 0, sg = 0, sb = 0, sa = 0;
        for (let iy = iy0; iy <= iy1; iy++) {
          const yLo = iy * dh > sy0 ? iy * dh : sy0;
          const yHi = (iy + 1) * dh < sy1 ? (iy + 1) * dh : sy1;
          const wy = yHi - yLo;
          const row = iy * sw * 4;
          const p0 = row + ix0 * 4;
          let rr = src[p0] * wx0;
          let rg = src[p0 + 1] * wx0;
          let rb = src[p0 + 2] * wx0;
          let ra = src[p0 + 3] * wx0;
          if (ix0 + 1 < ix1) {
            let ir = 0, ig = 0, ib = 0, ia = 0;
            for (let ix = ix0 + 1; ix < ix1; ix++) {
              const p = row + ix * 4;
              ir += src[p];
              ig += src[p + 1];
              ib += src[p + 2];
              ia += src[p + 3];
            }
            rr += ir * dw;
            rg += ig * dw;
            rb += ib * dw;
            ra += ia * dw;
          }
          if (ix1 > ix0) {
            const p1 = row + ix1 * 4;
            rr += src[p1] * wx1;
            rg += src[p1 + 1] * wx1;
            rb += src[p1 + 2] * wx1;
            ra += src[p1 + 3] * wx1;
          }
          sr += rr * wy;
          sg += rg * wy;
          sb += rb * wy;
          sa += ra * wy;
        }
        let a = Math.floor((sa * 2 + totalW) / den);
        if (a > 255) a = 255;
        let r = Math.floor((sr * 2 + totalW) / den);
        let g = Math.floor((sg * 2 + totalW) / den);
        let bl = Math.floor((sb * 2 + totalW) / den);
        if (r > a) r = a;
        if (g > a) g = a;
        if (bl > a) bl = a;
        const dst = dstRow + x * 4;
        out[dst] = r;
        out[dst + 1] = g;
        out[dst + 2] = bl;
        out[dst + 3] = a;
      }
    }
  }
  function downscaleRawPremul(src, sw, sh, dw, dh) {
    const out = new Uint8Array(dw * dh * 4);
    if (dw <= sw && dh <= sh) {
      downscaleRawPremulRows(src, sw, sh, out, dw, dh, 0, dh);
      return out;
    }
    const sxScale = sw / dw;
    const syScale = sh / dh;
    for (let y = 0; y < dh; y++) {
      const fy = (y + 0.5) * syScale - 0.5;
      const y0 = fy < 0 ? 0 : (fy >= sh ? sh - 1 : Math.floor(fy));
      const y1 = y0 + 1 < sh ? y0 + 1 : sh - 1;
      const wy = (fy < 0 || fy >= sh - 1) ? 0 : fy - y0;
      const wy0 = 1 - wy;
      const row0 = y0 * sw * 4;
      const row1 = y1 * sw * 4;
      const dstRow = y * dw * 4;
      for (let x = 0; x < dw; x++) {
        const fx = (x + 0.5) * sxScale - 0.5;
        const x0 = fx < 0 ? 0 : (fx >= sw ? sw - 1 : Math.floor(fx));
        const x1 = x0 + 1 < sw ? x0 + 1 : sw - 1;
        const wx = (fx < 0 || fx >= sw - 1) ? 0 : fx - x0;
        const wx0 = 1 - wx;
        const p00 = row0 + x0 * 4;
        const p10 = row0 + x1 * 4;
        const p01 = row1 + x0 * 4;
        const p11 = row1 + x1 * 4;
        const w00 = wx0 * wy0;
        const w10 = wx * wy0;
        const w01 = wx0 * wy;
        const w11 = wx * wy;
        let a = Math.round(src[p00 + 3] * w00 + src[p10 + 3] * w10 + src[p01 + 3] * w01 + src[p11 + 3] * w11);
        if (a < 0) a = 0;
        else if (a > 255) a = 255;
        const dst = dstRow + x * 4;
        for (let c = 0; c < 3; c++) {
          let v = Math.round(src[p00 + c] * w00 + src[p10 + c] * w10 + src[p01 + c] * w01 + src[p11 + c] * w11);
          if (v < 0) v = 0;
          else if (v > a) v = a;
          out[dst + c] = v;
        }
        out[dst + 3] = a;
      }
    }
    return out;
  }
  async function downscaleRawPremulAsync(src, sw, sh, dw, dh, isAlive) {
    const out = new Uint8Array(dw * dh * 4);
    const SLICE_SRC_PX = 262144;
    const srcRowsPerDstRow = Math.max(1, Math.ceil(sh / dh));
    const srcPxPerDstRow = Math.max(1, sw * srcRowsPerDstRow);
    if (srcPxPerDstRow <= SLICE_SRC_PX) {
      const rowsPerChunk = Math.max(1, Math.min(dh, Math.floor(SLICE_SRC_PX / srcPxPerDstRow)));
      for (let y = 0; y < dh; y += rowsPerChunk) {
        await new Promise((r) => setTimeout(r, 0));
        if (!isAlive()) return null;
        downscaleRawPremulRows(src, sw, sh, out, dw, dh, y, Math.min(dh, y + rowsPerChunk));
      }
      return out;
    }
    // Extreme vertical compression (single dst row > SLICE_SRC_PX src pixels, e.g. 2048x16384 -> 1x1):
    // slice each dst row into source-row strips and accumulate exact integer weights per column.
    const totalW = sw * sh;
    const den = totalW * 2;
    const srcRowsStep = Math.max(1, Math.floor(SLICE_SRC_PX / Math.max(1, sw)));
    const acc = new Float64Array(dw * 4);
    for (let y = 0; y < dh; y++) {
      const sy0 = y * sh;
      const sy1 = (y + 1) * sh;
      const iy0 = Math.floor(sy0 / dh);
      const iy1 = Math.floor((sy1 - 1) / dh);
      acc.fill(0);
      for (let strip = iy0; strip <= iy1; strip += srcRowsStep) {
        await new Promise((r) => setTimeout(r, 0));
        if (!isAlive()) return null;
        const stripEnd = Math.min(iy1, strip + srcRowsStep - 1);
        for (let iy = strip; iy <= stripEnd; iy++) {
          const yLo = iy * dh > sy0 ? iy * dh : sy0;
          const yHi = (iy + 1) * dh < sy1 ? (iy + 1) * dh : sy1;
          const wy = yHi - yLo;
          const row = iy * sw * 4;
          for (let x = 0; x < dw; x++) {
            const sx0 = x * sw;
            const sx1 = (x + 1) * sw;
            const ix0 = Math.floor(sx0 / dw);
            const ix1 = Math.floor((sx1 - 1) / dw);
            const wx0 = ix0 === ix1 ? sw : ((ix0 + 1) * dw - sx0);
            const wx1 = ix0 === ix1 ? 0 : (sx1 - ix1 * dw);
            const p0 = row + ix0 * 4;
            let rr = src[p0] * wx0;
            let rg = src[p0 + 1] * wx0;
            let rb = src[p0 + 2] * wx0;
            let ra = src[p0 + 3] * wx0;
            if (ix0 + 1 < ix1) {
              let ir = 0, ig = 0, ib = 0, ia = 0;
              for (let ix = ix0 + 1; ix < ix1; ix++) {
                const p = row + ix * 4;
                ir += src[p];
                ig += src[p + 1];
                ib += src[p + 2];
                ia += src[p + 3];
              }
              rr += ir * dw;
              rg += ig * dw;
              rb += ib * dw;
              ra += ia * dw;
            }
            if (ix1 > ix0) {
              const p1 = row + ix1 * 4;
              rr += src[p1] * wx1;
              rg += src[p1 + 1] * wx1;
              rb += src[p1 + 2] * wx1;
              ra += src[p1 + 3] * wx1;
            }
            const ao = x * 4;
            acc[ao] += rr * wy;
            acc[ao + 1] += rg * wy;
            acc[ao + 2] += rb * wy;
            acc[ao + 3] += ra * wy;
          }
        }
      }
      const dstRow = y * dw * 4;
      for (let x = 0; x < dw; x++) {
        const ao = x * 4;
        let a = Math.floor((acc[ao + 3] * 2 + totalW) / den);
        if (a > 255) a = 255;
        let r = Math.floor((acc[ao] * 2 + totalW) / den);
        let g = Math.floor((acc[ao + 1] * 2 + totalW) / den);
        let bl = Math.floor((acc[ao + 2] * 2 + totalW) / den);
        if (r > a) r = a;
        if (g > a) g = a;
        if (bl > a) bl = a;
        const dst = dstRow + x * 4;
        out[dst] = r;
        out[dst + 1] = g;
        out[dst + 2] = bl;
        out[dst + 3] = a;
      }
    }
    return out;
  }
  function glMaxTex(g) {
    const v = g && typeof g.getParameter === 'function' ? g.getParameter(g.MAX_TEXTURE_SIZE) : 0;
    return typeof v === 'number' && v > 0 ? v : 4096;
  }
  function glDrainError(g) {
    if (!g || typeof g.getError !== 'function') return;
    const noErr = typeof g.NO_ERROR === 'number' ? g.NO_ERROR : 0;
    for (let i = 0; i < 8; i++) {
      const e = g.getError();
      if (typeof e !== 'number' || e === noErr) break;
    }
  }
  function glHasError(g) {
    if (!g || typeof g.getError !== 'function') return false;
    const noErr = typeof g.NO_ERROR === 'number' ? g.NO_ERROR : 0;
    const e = g.getError();
    return typeof e === 'number' && e !== noErr;
  }
  const SVG_SNIFF = [/^<svg[\s>]/i, /^<\?xml[\s\S]*?<svg[\s>]/i, /^<!DOCTYPE\s+svg[\s>]/i];
  // an SVG by its type, else by its first bytes (raw bytes from imageLoadBytes have no type; a server may leave it out)
  async function looksLikeSvg(blob) {
    if (blob.type && /svg/i.test(blob.type)) return true;
    if (!(blob.size > 0 && blob.size <= 16 * 1024 * 1024)) return false;
    const head = (await blob.slice(0, 512).text()).replace(/^\uFEFF/, '').replace(/^\s+/, '');
    return SVG_SNIFF.some((re) => re.test(head));
  }
  // an SVG with no width or height of its own: its viewBox's, else a stand-in
  async function svgFallbackSize(blob, maxPx) {
    const head = (await blob.slice(0, 4096).text()).slice(0, 4096);
    const m = /viewBox\s*=\s*["']\s*([-+.\deE]+)[\s,]+([-+.\deE]+)[\s,]+([-+.\deE]+)[\s,]+([-+.\deE]+)\s*["']/i.exec(head);
    if (m) {
      const w = parseFloat(m[3]), h = parseFloat(m[4]);
      if (w > 0 && h > 0) return [w, h];
    }
    const fb = maxPx > 0 ? Math.min(maxPx, 300) : 300;
    return [fb, fb];
  }
  async function decodeViaImage(blob, maxPx) {
    const svg = await looksLikeSvg(blob);
    const typed = svg && !/svg/i.test(blob.type || '') ? new Blob([blob], { type: 'image/svg+xml' }) : blob;
    const url = URL.createObjectURL(typed);
    try {
      const img = new Image();
      img.decoding = 'async';
      await new Promise((ok, fail) => {
        img.onload = ok;
        img.onerror = () => fail(new Error('image did not load'));
        img.src = url;
      });
      if (typeof img.decode === 'function') { try { await img.decode(); } catch (_) { /* loaded already */ } }
      let ow = img.naturalWidth || img.width || 0, oh = img.naturalHeight || img.height || 0;
      if (!(ow > 0 && oh > 0)) {
        if (!svg) throw new Error('image has no size');
        [ow, oh] = await svgFallbackSize(typed, maxPx);
      }
      const k = maxPx > 0 ? Math.min(1, maxPx / Math.max(ow, oh)) : 1;
      const tw = Math.max(1, Math.round(ow * k)), th = Math.max(1, Math.round(oh * k));
      const c = document.createElement('canvas');
      c.width = tw;
      c.height = th;
      c.getContext('2d').drawImage(img, 0, 0, tw, th);
      const bmp = await createImageBitmap(c);
      return { bmp, ow: Math.round(ow), oh: Math.round(oh), blob: typed };
    } finally {
      URL.revokeObjectURL(url);
    }
  }
  async function decodeImage(id, srcData, maxPx) {
    const im = images.get(id);
    const isBytes = ArrayBuffer.isView(srcData);
    if (isBytes) {
      const raw = parseRawPremul(srcData);
      if (raw !== null) {
        const gen = (im.gen = (im.gen || 0) + 1);
        const isAlive = () => images.get(id) === im && im.gen === gen;
        await Promise.resolve();
        if (!isAlive()) return;
        if (!raw.ok) {
          im.state = -1;
          tell(OUTSIDE_IMAGE, id, -1);
          H.requestFrame();
          return;
        }
        im.bytes = srcData;
        im.blob = null;
        im.maxPx = maxPx;
        im.lostRecoverable = false;
        try {
          if (activeBackendKind === 'pending') {
            await H.ready;
            if (!isAlive() || stopped) return;
          }
          if (activeBackendKind === 'none') {
            im.state = -1;
            tell(OUTSIDE_IMAGE, id, -1);
            H.requestFrame();
            return;
          }
          if (activeBackendKind === 'webgpu') {
            if (!isWgpuActive()) {
              im.state = 0;
              im.lostRecoverable = true;
              return;
            }
            const devMax = (wgpuState.device.limits && wgpuState.device.limits.maxTextureDimension2D) || 4096;
            const effMax = maxPx > 0 ? Math.min(maxPx, devMax) : devMax;
            let tw = raw.w, th = raw.h, px = raw.pixels;
            if (Math.max(tw, th) > effMax) {
              const k = effMax / Math.max(tw, th);
              tw = Math.max(1, Math.min(effMax, Math.round(raw.w * k)));
              th = Math.max(1, Math.min(effMax, Math.round(raw.h * k)));
              px = await downscaleRawPremulAsync(raw.pixels, raw.w, raw.h, tw, th, isAlive);
              if (px === null || !isAlive()) return;
              if (!isWgpuActive()) {
                im.state = 0;
                im.lostRecoverable = true;
                return;
              }
            }
            const ownedCopy = px !== raw.pixels;
            if (ownedCopy) {
              const bRes = wgpuReserveImageBudget(im, px.byteLength);
              if (bRes === 'fallback') return;
              if (bRes === 'fail') {
                im.state = -1;
                tell(OUTSIDE_IMAGE, id, -1);
                H.requestFrame();
                return;
              }
            }
            const wt = wgpuUploadRgbaTexture(tw, th, px);
            if (!wt) {
              if (ownedCopy) cpuImagePixelsBytes = Math.max(0, cpuImagePixelsBytes - px.byteLength);
              im.state = -1;
            } else {
              Object.assign(im, {
                state: 1, tex: null, wgpuTex: wt.tex, wgpuView: wt.view, w: tw, h: th, ow: raw.w, oh: raw.h,
                mips: wt.mips, gamutP3: 0, cpuPixels: px, cpuPixelsOwned: ownedCopy, bytes: srcData, blob: null, maxPx, lostRecoverable: false,
              });
            }
            if (!isAlive()) return;
            tell(OUTSIDE_IMAGE, id, im.state);
            H.requestFrame();
            return;
          }
          let gl = mainGl();
          if (!gl || (gl.isContextLost && gl.isContextLost())) {
            im.state = -1;
            im.lostRecoverable = true;
            tell(OUTSIDE_IMAGE, id, -1);
            H.requestFrame();
            return;
          }
          const devMax = glMaxTex(gl);
          const effMax = maxPx > 0 ? Math.min(maxPx, devMax) : devMax;
          let tw = raw.w, th = raw.h, px = raw.pixels;
          if (Math.max(tw, th) > effMax) {
            const k = effMax / Math.max(tw, th);
            tw = Math.max(1, Math.min(effMax, Math.round(raw.w * k)));
            th = Math.max(1, Math.min(effMax, Math.round(raw.h * k)));
            px = await downscaleRawPremulAsync(raw.pixels, raw.w, raw.h, tw, th, isAlive);
            if (px === null || !isAlive()) return;
            gl = mainGl();
            if (!gl || (gl.isContextLost && gl.isContextLost())) {
              im.state = 0;
              im.lostRecoverable = true;
              return;
            }
          }
          glDrainError(gl);
          const tex = gl.createTexture();
          if (!tex) {
            if (gl.isContextLost && gl.isContextLost()) {
              im.state = 0;
              im.lostRecoverable = true;
              return;
            }
            im.state = -1;
          } else {
            gl.bindTexture(gl.TEXTURE_2D, tex);
            gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
            gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
            gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, tw, th, 0, gl.RGBA, gl.UNSIGNED_BYTE, px);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
            gl.generateMipmap(gl.TEXTURE_2D);
            const lost = !!(gl.isContextLost && gl.isContextLost());
            if (lost) {
              gl.deleteTexture(tex);
              im.state = 0;
              im.lostRecoverable = true;
              return;
            }
            if (glHasError(gl)) {
              gl.deleteTexture(tex);
              im.state = -1;
            } else {
              Object.assign(im, {
                state: 1, tex, w: tw, h: th, ow: raw.w, oh: raw.h, mips: mipCount(tw, th),
                bytes: srcData, blob: null, maxPx, lostRecoverable: false, gamutP3: 0,
              });
              invalidatePopupImage(id);
            }
          }
        } catch (e) {
          if (!isAlive()) return;
          const glNow = mainGl();
          if (!glNow || (glNow.isContextLost && glNow.isContextLost())) {
            im.state = 0;
            im.lostRecoverable = true;
            return;
          }
          im.state = -1;
        }
        if (!isAlive()) return;
        tell(OUTSIDE_IMAGE, id, im.state);
        H.requestFrame();
        return;
      }
    }
    try {
      const blob = isBytes ? new Blob([srcData]) : srcData;
      let bmp, ow, oh, storedBlob = blob;
      if (blob.type && /svg/i.test(blob.type)) {
        ({ bmp, ow, oh, blob: storedBlob } = await decodeViaImage(blob, maxPx));
      } else {
        let raw = null;
        try { raw = await createImageBitmap(blob); } catch (e) { raw = null; }
        if (raw) {
          bmp = raw;
          ow = bmp.width; oh = bmp.height;
          const big = Math.max(ow, oh);
          const k = (big <= 4096 && maxPx > 0 && big <= maxPx * 2) ? 1 : (maxPx > 0 ? Math.min(1, maxPx / big) : 1);
          if (k < 1) {
            const small = await createImageBitmap(bmp, {
              resizeWidth: Math.max(1, Math.round(ow * k)),
              resizeHeight: Math.max(1, Math.round(oh * k)),
              resizeQuality: 'high',
            });
            bmp.close();
            bmp = small;
          }
        } else {
          ({ bmp, ow, oh, blob: storedBlob } = await decodeViaImage(blob, maxPx));
        }
      }
      if (!images.has(id)) return bmp.close();
      if (activeBackendKind === 'pending') {
        await H.ready;
        if (!images.has(id) || stopped) return bmp.close();
      }
      if (activeBackendKind === 'none') {
        bmp.close();
        im.state = -1;
        tell(OUTSIDE_IMAGE, id, -1);
        H.requestFrame();
        return;
      }
      if (activeBackendKind === 'webgpu') {
        if (!isWgpuActive()) {
          bmp.close();
          im.state = 0;
          im.lostRecoverable = true;
          return;
        }
        const needBytes = bmp.width * bmp.height * 4;
        im.blob = storedBlob;
        im.maxPx = maxPx;
        const bRes = wgpuReserveImageBudget(im, needBytes);
        if (bRes === 'fallback') {
          bmp.close();
          return;
        }
        if (bRes === 'fail') {
          bmp.close();
          im.state = -1;
          tell(OUTSIDE_IMAGE, id, -1);
          H.requestFrame();
          return;
        }
        const wt = wgpuUploadBitmapTexture(bmp);
        const cpuPixels = wt ? extractPremulBitmapPixels(bmp) : null;
        bmp.close();
        if (!wt || !cpuPixels) {
          cpuImagePixelsBytes = Math.max(0, cpuImagePixelsBytes - needBytes);
          if (wt && wt.tex) destroyWgpuTex(wt.tex);
          im.state = -1;
        } else {
          Object.assign(im, {
            state: 1, tex: null, wgpuTex: wt.tex, wgpuView: wt.view, w: wt.w, h: wt.h, ow, oh,
            mips: wt.mips, gamutP3: wt.gamutP3 ? 1 : 0, cpuPixels, cpuPixelsOwned: true, blob: storedBlob, maxPx, lostRecoverable: false,
          });
        }
        tell(OUTSIDE_IMAGE, id, im.state);
        H.requestFrame();
        return;
      }
      // (the page's canvas's: a window beside it takes a copy of its own as it first draws it, slotTex)
      const gl = mainGl();
      const tex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);
      try {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, bmp);
      } finally {
        // (back off whatever the upload did: left on, the instances' float texels written after it come out premultiplied)
        gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
      }
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.generateMipmap(gl.TEXTURE_2D);
      Object.assign(im, { state: 1, tex, w: bmp.width, h: bmp.height, ow, oh, mips: mipCount(bmp.width, bmp.height), gamutP3: (gl.unpackColorSpace === 'display-p3') ? 1 : 0, blob: storedBlob, maxPx });
      invalidatePopupImage(id);
      bmp.close();
    } catch (e) {
      if (!images.has(id)) return;
      im.state = -1;
    }
    tell(OUTSIDE_IMAGE, id, im.state);
    H.requestFrame();
  }
  H.imageLoad = (src, maxPx) => {
    const id = ++nextImage;
    images.set(id, { state: 0 });
    fetch(src).then((r) => (r.ok ? r.blob() : Promise.reject(r.status)))
      .then((b) => decodeImage(id, b, maxPx))
      .catch(() => {
        const im = images.get(id);
        if (!im || im.state !== 0) return;
        im.state = -1;
        tell(OUTSIDE_IMAGE, id, -1);
        H.requestFrame();
      });
    return id;
  };
  H.imageLoadBytes = (bytes, maxPx) => {
    const id = ++nextImage;
    images.set(id, { state: 0 });
    decodeImage(id, bytes, maxPx);
    return id;
  };
  H.imageInfo = (id, out) => {
    const im = images.get(id);
    if (!im) return -1;
    if (im.state === 1) {
      out[0] = im.w; out[1] = im.h; out[2] = im.ow; out[3] = im.oh;
    }
    return im.state;
  };
  // a ready image's pixels read back from its texture through a framebuffer of its own (premultiplied RGBA, rows from
  // the top as it was uploaded)
  H.imagePixels = (id, out) => {
    const im = images.get(id);
    if (!im || im.state !== 1 || out.length < im.w * im.h * 4) return 0;
    if (im.cpuPixels) {
      const need = im.w * im.h * 4;
      if (im.cpuPixels.length < need) return 0;
      for (let i = 0; i < need; i++) out[i] = im.cpuPixels[i];
      return 1;
    }
    if (!im.tex) return 0;
    const gl = mainGl();
    if (!gl) return 0;
    const was = gl.getParameter(gl.FRAMEBUFFER_BINDING);
    const fb = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, im.tex, 0);
    let ok = gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE;
    if (ok) {
      const px = new Uint8Array(im.w * im.h * 4);
      gl.readPixels(0, 0, im.w, im.h, gl.RGBA, gl.UNSIGNED_BYTE, px);
      for (let i = 0; i < px.length; i++) out[i] = px[i];
    }
    gl.bindFramebuffer(gl.FRAMEBUFFER, was);
    gl.deleteFramebuffer(fb);
    return ok ? 1 : 0;
  };
  H.imageFree = (id) => {
    const im = images.get(id);
    if (im) {
      if (im.wgpuTex) {
        destroyWgpuTex(im.wgpuTex);
        im.wgpuTex = null; im.wgpuView = null;
      }
      if (im.cpuPixelsOwned && im.cpuPixels) {
        cpuImagePixelsBytes = Math.max(0, cpuImagePixelsBytes - im.cpuPixels.byteLength);
      }
      im.cpuPixels = null;
      im.cpuPixelsOwned = false;
      if (im.tex) {
        const g = mainGl();
        if (g) g.deleteTexture(im.tex);
      }
    }
    images.delete(id);
    // (what was told of it forgotten with it: a page that shows and lets go of pictures without end keeps no key each)
    told.delete(OUTSIDE_IMAGE + ':' + id);
    slotsForget(id);
  };

  // ---- PDFs (hostapi pdf_*, pluggable via H.pdfProvider) ----
  // Invar itself ships no PDF worker or wire protocol: apps attach `H.pdfProvider` with
  // `{ open(bytes) -> Promise<{ handle?, pages, sizes }>, render(handle, page, maxPx) -> Promise<{ w, h, ow?, oh?, rgba }>, close(handle) }`.
  // When unset, `H.pdfOpen` returns 0 synchronously.
  const PDF_MAX_PX = 4096;
  const pdfs = new Map();
  let nextPdf = 0;
  H.pdfProvider = null;

  function pumpPdfQueue(p) {
    if (p.active || p.closed) return;
    let job = null;
    while (p.queue.length > 0) {
      const cand = p.queue.pop(); // LIFO: prioritize the latest scrolled-into-view page
      const im = images.get(cand.id);
      if (im && im.gen === cand.gen) {
        job = cand;
        break;
      }
    }
    if (!job) return;
    p.active = true;
    const g0 = mainGl();
    const devMax = isWgpuActive()
      ? ((wgpuState.device.limits && wgpuState.device.limits.maxTextureDimension2D) || PDF_MAX_PX)
      : (g0 ? glMaxTex(g0) : PDF_MAX_PX);
    const reqPx = job.maxPx > 0 ? job.maxPx : 1024;
    const effMax = Math.max(1, Math.min(reqPx, devMax, PDF_MAX_PX));
    Promise.resolve()
      .then(() => p.provider.render(p.handle, job.page, effMax))
      .then(
        async (res) => {
          const im = images.get(job.id);
          if (!im || im.gen !== job.gen) return;
          if (p.closed || !res || !(res.w > 0) || !(res.h > 0) || !res.rgba || res.rgba.byteLength < res.w * res.h * 4) {
            im.state = -1;
            tell(OUTSIDE_IMAGE, job.id, -1);
            H.requestFrame();
            return;
          }
          if (activeBackendKind === 'pending') {
            await H.ready;
            const im2 = images.get(job.id);
            if (!im2 || im2 !== im || im2.gen !== job.gen || p.closed || stopped) return;
          }
          if (activeBackendKind === 'none') {
            im.state = -1;
            tell(OUTSIDE_IMAGE, job.id, -1);
            H.requestFrame();
            return;
          }
          if (activeBackendKind === 'webgpu') {
            if (!isWgpuActive()) {
              im.state = 0;
              im.lostRecoverable = true;
              return;
            }
            const px = res.rgba instanceof Uint8Array
              ? res.rgba
              : new Uint8Array(res.rgba.buffer, res.rgba.byteOffset, res.rgba.byteLength);
            const bRes = wgpuReserveImageBudget(im, px.byteLength);
            if (bRes === 'fallback') return;
            if (bRes === 'fail') {
              im.state = -1;
              tell(OUTSIDE_IMAGE, job.id, -1);
              H.requestFrame();
              return;
            }
            const wt = wgpuUploadRgbaTexture(res.w, res.h, px);
            if (!wt) {
              cpuImagePixelsBytes = Math.max(0, cpuImagePixelsBytes - px.byteLength);
              im.state = -1;
              tell(OUTSIDE_IMAGE, job.id, -1);
              H.requestFrame();
              return;
            }
            const ow = Math.round(res.ow > 0 ? res.ow : (p.sizes[job.page * 2] || res.w));
            const oh = Math.round(res.oh > 0 ? res.oh : (p.sizes[job.page * 2 + 1] || res.h));
            Object.assign(im, {
              state: 1, tex: null, wgpuTex: wt.tex, wgpuView: wt.view, w: res.w, h: res.h, ow, oh,
              mips: wt.mips, gamutP3: 0, cpuPixels: px, cpuPixelsOwned: true, lostRecoverable: false,
            });
            tell(OUTSIDE_IMAGE, job.id, 1);
            H.requestFrame();
            return;
          }
          const g = mainGl();
          if (!g || (g.isContextLost && g.isContextLost())) {
            im.state = 0;
            im.lostRecoverable = true;
            return;
          }
          glDrainError(g);
          const tex = g.createTexture();
          if (!tex) {
            if (g.isContextLost && g.isContextLost()) {
              im.state = 0;
              im.lostRecoverable = true;
              return;
            }
            im.state = -1;
            tell(OUTSIDE_IMAGE, job.id, -1);
            H.requestFrame();
            return;
          }
          const px = res.rgba instanceof Uint8Array
            ? res.rgba
            : new Uint8Array(res.rgba.buffer, res.rgba.byteOffset, res.rgba.byteLength);
          g.bindTexture(g.TEXTURE_2D, tex);
          g.pixelStorei(g.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
          g.pixelStorei(g.UNPACK_ALIGNMENT, 4);
          g.texImage2D(g.TEXTURE_2D, 0, g.RGBA, res.w, res.h, 0, g.RGBA, g.UNSIGNED_BYTE, px);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_MIN_FILTER, g.LINEAR_MIPMAP_LINEAR);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_MAG_FILTER, g.LINEAR);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_WRAP_S, g.CLAMP_TO_EDGE);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_WRAP_T, g.CLAMP_TO_EDGE);
          g.generateMipmap(g.TEXTURE_2D);
          if (g.isContextLost && g.isContextLost()) {
            g.deleteTexture(tex);
            im.state = 0;
            im.lostRecoverable = true;
            return;
          }
          if (glHasError(g)) {
            g.deleteTexture(tex);
            im.state = -1;
            tell(OUTSIDE_IMAGE, job.id, -1);
            H.requestFrame();
            return;
          }
          const ow = Math.round(res.ow > 0 ? res.ow : (p.sizes[job.page * 2] || res.w));
          const oh = Math.round(res.oh > 0 ? res.oh : (p.sizes[job.page * 2 + 1] || res.h));
          Object.assign(im, {
            state: 1,
            tex,
            w: res.w,
            h: res.h,
            ow,
            oh,
            mips: mipCount(res.w, res.h),
            gamutP3: 0,
            lostRecoverable: false,
          });
          invalidatePopupImage(job.id);
          tell(OUTSIDE_IMAGE, job.id, 1);
          H.requestFrame();
        },
        () => {
          const im = images.get(job.id);
          if (!im || im.gen !== job.gen) return;
          im.state = -1;
          tell(OUTSIDE_IMAGE, job.id, -1);
          H.requestFrame();
        }
      )
      .finally(() => {
        p.active = false;
        pumpPdfQueue(p);
      });
  }

  function enqueuePdfPage(id, im) {
    const p = pdfs.get(im.pdf.doc);
    if (!p || p.closed || p.state !== 1 || im.pdf.page < 0 || im.pdf.page >= p.pages) {
      im.state = -1;
      tell(OUTSIDE_IMAGE, id, -1);
      H.requestFrame();
      return;
    }
    p.queue.push({ id, gen: im.gen, page: im.pdf.page, maxPx: im.maxPx });
    pumpPdfQueue(p);
  }

  H.pdfOpen = (bytes) => {
    const provider = H.pdfProvider;
    if (!provider || typeof provider.open !== 'function' || !bytes) return 0;
    const doc = ++nextPdf;
    const abort = typeof AbortController === 'function' ? new AbortController() : null;
    const entry = { state: 0, provider, handle: null, pages: -2, sizes: null, closed: false, abort, queue: [], active: false };
    pdfs.set(doc, entry);
    Promise.resolve()
      .then(() => provider.open(bytes, abort ? { signal: abort.signal } : undefined))
      .then(
        (res) => {
          if (entry.closed) {
            if (res && res.handle !== undefined && typeof provider.close === 'function') {
              try { provider.close(res.handle); } catch {}
            }
            return;
          }
          if (!res || !Number.isInteger(res.pages) || res.pages < 0 || !res.sizes || res.sizes.length < res.pages * 2) {
            entry.state = -1;
            entry.pages = -1;
            tell(OUTSIDE_PDF, doc, -1);
            H.requestFrame();
            return;
          }
          entry.handle = res.handle !== undefined ? res.handle : doc;
          entry.pages = res.pages;
          entry.sizes = res.sizes;
          entry.state = 1;
          tell(OUTSIDE_PDF, doc, 1);
          H.requestFrame();
        },
        () => {
          if (entry.closed) return;
          entry.state = -1;
          entry.pages = -1;
          tell(OUTSIDE_PDF, doc, -1);
          H.requestFrame();
        }
      );
    return doc;
  };
  H.pdfPages = (doc) => {
    const p = pdfs.get(doc);
    if (!p || p.closed) return -1;
    if (p.state === 0) return -2;
    return p.state === 1 ? p.pages : -1;
  };
  H.pdfPageSize = (doc, page, out) => {
    out[0] = 0;
    out[1] = 0;
    const p = pdfs.get(doc);
    if (!p || p.closed || p.state !== 1 || page < 0 || page >= p.pages) return;
    out[0] = p.sizes[page * 2] || 0;
    out[1] = p.sizes[page * 2 + 1] || 0;
  };
  H.pdfPageLoad = (doc, page, maxPx) => {
    const id = ++nextImage;
    const im = { state: 0, gen: 1, pdf: { doc, page }, maxPx, lostRecoverable: false };
    images.set(id, im);
    enqueuePdfPage(id, im);
    return id;
  };
  H.pdfClose = (doc) => {
    const p = pdfs.get(doc);
    if (!p) return;
    p.closed = true;
    const dropped = p.queue.splice(0);
    for (const job of dropped) {
      const im = images.get(job.id);
      if (im && im.gen === job.gen) {
        im.state = -1;
        tell(OUTSIDE_IMAGE, job.id, -1);
      }
    }
    pdfs.delete(doc);
    told.delete(OUTSIDE_PDF + ':' + doc);
    if (p.abort) {
      try { p.abort.abort(); } catch {}
    }
    if (p.handle !== null && p.provider && typeof p.provider.close === 'function') {
      try { p.provider.close(p.handle); } catch {}
    }
  };

  // ---- streams (packages/hostapi/src/stream.pion) ----
  // A picture decoded frame by frame: H.264 by WebCodecs' VideoDecoder where the browser has one (AVCC as it is, the
  // avcC its description), JPEG by createImageBitmap. Each frame decoded is kept until the app shows it ("f TS W H",
  // then streamShow: uploaded into the stream's texture), or a later one; frames let go ("d TS": no decoder or not past
  // a key frame, the older of two it holds, those inside as it starts anew, a JPEG that does not decode) and the
  // decoder broken ("b": an error) told the same way, each asking for a frame.
  const STREAM_TEX = 4194304;
  // Adaptive jitter-absorbing presentation clock and four-state catch-up pacer for H.264 streams.
  const CLOCK_WINDOW_MS = 5000;
  const JITTER_WINDOW_MS = 2000;
  const JITTER_QUANTILE = 0.95;
  const MAX_HOLD_MS = 60;
  const HOLD_DECAY = 0.04;
  const CLOCK_JUMP_MS = 500;
  // (a frame after this long with none: shown as it comes, held for no jitter; a run of more than OVERRUN_DUE due, or
  // the one shown held past OVERRUN_STAY_MS: overrun, the newest shown)
  const SILENCE_MS = 200;
  const OVERRUN_DUE = 10;
  const OVERRUN_STAY_MS = 180;
  const streams = new Map();
  let nextStream = 0, streamShows = 0;
  // (a VideoDecoder that takes no H.264, as Chromium's own build has: asked once as the page loads, the app's first
  // frame held until it is answered, so that h264_here is the same from the app's start). Asked of what a station
  // sends: High (its helper's VideoToolbox and Windows' Media Foundation ask for it first, AutoLevel: ScreenView.swift,
  // encode.rs), so that a browser whose decoder takes Baseline alone shows no stream it cannot decode, at a 1920 × 1080
  // view's level, 4.2 (a viewer's maxWidth, Android's ScreenSession).
  const H264_PROBE_TIMEOUT_MS = 1500;
  let hasVideoDecoder = false;
  const h264Asked = (() => {
    if (typeof VideoDecoder === 'undefined' || typeof VideoDecoder.isConfigSupported !== 'function') {
      return Promise.resolve();
    }
    let probe;
    try {
      probe = VideoDecoder.isConfigSupported({ codec: 'avc1.64002A', codedWidth: 1920, codedHeight: 1080, optimizeForLatency: true });
    } catch (_) {
      return Promise.resolve();
    }
    if (!probe || typeof probe.then !== 'function') {
      hasVideoDecoder = !!(probe && probe.supported);
      return Promise.resolve();
    }
    return new Promise((resolve) => {
      let settled = false;
      let timer = null;
      const done = () => {
        if (settled) return;
        settled = true;
        if (timer !== null) {
          if (typeof clearTimeout === 'function') clearTimeout(timer);
          timer = null;
        }
        resolve();
      };
      if (typeof setTimeout === 'function') {
        timer = setTimeout(() => {
          timer = null;
          done();
        }, H264_PROBE_TIMEOUT_MS);
      }
      try {
        probe.then(
          (r) => { hasVideoDecoder = !!(r && r.supported); done(); },
          () => { done(); },
        );
      } catch (_) {
        done();
      }
    });
  })();
  H.h264Here = () => (hasVideoDecoder ? 1 : 0);
  const num = (v) => String(v);
  const MAX_DECODER_FAIL_STREAK = 3;
  function say(s, e) {
    if (s.closed) return;
    if (e === 'b') {
      if (s.brokenPending) return;
      s.brokenPending = true;
    }
    s.events.push(e);
    H.requestFrame();
  }
  function observeArrival(s, ts, arrivedMs) {
    const offset = arrivedMs - ts / 1000;
    let immediate = arrivedMs - s.lastArrivalMs >= SILENCE_MS;
    const last = s.samples.length ? s.samples[s.samples.length - 1] : null;
    if (last && Math.abs(offset - last.offset) > CLOCK_JUMP_MS) {
      s.samples = [];
      s.lows = [];
      s.holdMs = 0;
      immediate = true;
    }
    const previous = s.samples.length ? s.samples[s.samples.length - 1].time : arrivedMs;
    const sample = { time: arrivedMs, offset, late: 0 };
    s.samples.push(sample);
    while (s.lows.length && s.lows[s.lows.length - 1].offset >= offset) s.lows.pop();
    s.lows.push(sample);
    while (s.samples[0].time < arrivedMs - CLOCK_WINDOW_MS) {
      if (s.lows[0] === s.samples[0]) s.lows.shift();
      s.samples.shift();
    }
    const base = s.lows[0].offset;
    sample.late = offset - base;
    const recent = [];
    for (let i = s.samples.length - 1; i >= 0 && s.samples[i].time >= arrivedMs - JITTER_WINDOW_MS; i--) {
      recent.push(s.samples[i].late);
    }
    recent.sort((a, b) => a - b);
    const target = Math.min(MAX_HOLD_MS, recent[Math.floor(JITTER_QUANTILE * (recent.length - 1))]);
    s.holdMs = target >= s.holdMs ? target : Math.max(target, s.holdMs - (arrivedMs - previous) * HOLD_DECAY);
    s.lastArrivalMs = arrivedMs;
    return { base, immediate };
  }
  function isDue(s, item, now) {
    if (item.immediate) return true;
    return item.ts / 1000 + item.base + s.holdMs <= now + 1e-6;
  }
  function dueCount(s, now) {
    let count = 0;
    while (count < s.paced.length && isDue(s, s.paced[count], now)) count++;
    return count;
  }
  function waitUsOf(item, now) {
    const ms = now - item.arrived;
    return ms > 0 ? Math.min(0xffff_ffff, Math.round(ms * 1000)) : 0;
  }
  function presenterPhase(due, draws, backlogMs, sinceCatchUpMs, headOverstayMs) {
    if (due <= 2) return 'idle';
    if (due > OVERRUN_DUE || headOverstayMs > OVERRUN_STAY_MS) return 'overrun';
    if (due - draws <= 2) return 'idle';
    return backlogMs < 500 || sinceCatchUpMs < 250 ? 'backlog' : 'catchUp';
  }
  function trimDecoded(s, now, draws = 0) {
    let due = dueCount(s, now);
    const phase = presenterPhase(
      due, draws, now - (s.backlogSince ?? now), now - s.lastCatchUp,
      s.paced.length ? now - s.paced[0].arrived - s.holdMs : 0,
    );
    if (phase === 'idle') {
      s.backlogSince = null;
      return;
    }
    if (s.backlogSince === null) s.backlogSince = now;
    if (phase === 'backlog') return;
    do {
      const dropped = s.paced.shift();
      dropped.frame.close();
      due--;
      const waitUs = waitUsOf(dropped, now);
      say(s, waitUs > 0 ? `d ${num(dropped.ts)} ${waitUs}` : `d ${num(dropped.ts)}`);
    } while (phase === 'overrun' && due > 2);
    if (due <= 2) s.backlogSince = null;
    if (phase === 'catchUp') s.lastCatchUp = now;
  }
  function emitFrame(s, item, now) {
    s.decoded.push({ ts: item.ts, frame: item.frame, w: item.w, h: item.h });
    s.drawnThisFrame = true;
    const waitUs = waitUsOf(item, now);
    say(s, waitUs > 0 ? `f ${num(item.ts)} ${item.w} ${item.h} ${waitUs}` : `f ${num(item.ts)} ${item.w} ${item.h}`);
  }
  function schedulePresent(s) {
    if (!s.paceRaf && !s.closed) s.paceRaf = requestAnimationFrame(() => present(s));
  }
  function present(s) {
    s.paceRaf = 0;
    if (s.closed) return;
    s.drawnThisFrame = false;
    const now = performance.now();
    trimDecoded(s, now, 1);
    let drew = false;
    if (s.paced.length && isDue(s, s.paced[0], now)) {
      emitFrame(s, s.paced.shift(), now);
      drew = true;
    }
    if (drew || s.paced.length) schedulePresent(s);
  }
  function presentDecoded(s, item) {
    const now = performance.now();
    const immediate = !s.paced.length && !s.drawnThisFrame;
    s.paced.push(item);
    trimDecoded(s, now);
    if (immediate && s.paced.length && isDue(s, s.paced[0], now)) emitFrame(s, s.paced.shift(), now);
    if (s.paced.length || s.drawnThisFrame) schedulePresent(s);
  }
  function resetPace(s) {
    if (s.paceRaf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(s.paceRaf);
    s.paceRaf = 0;
    s.drawnThisFrame = false;
    s.backlogSince = null;
    s.lastCatchUp = -Infinity;
    s.samples = [];
    s.lows = [];
    s.holdMs = 0;
    s.lastArrivalMs = -Infinity;
    s.arrivals.clear();
    for (const f of s.paced) f.frame.close();
    s.paced = [];
  }
  // Stop the broken decoder and ask for a key frame (up to MAX_DECODER_FAIL_STREAK consecutive failures
  // without a decoded output on the current config). The decoder is recreated lazily on the next key frame
  // or fresh H.264 config rather than eagerly inside error(), so an async configure() failure or browser
  // idle-decoder reclamation cannot re-enter error() in a tight unbounded loop.
  function decoderFailed(s) {
    const decodedAny = s.decodedSinceStart > 0;
    stopDecoder(s);
    s.failStreak = decodedAny ? 0 : s.failStreak + 1;
    if (s.failStreak >= MAX_DECODER_FAIL_STREAK) {
      if (!s.configBad) {
        console.warn('stream ' + s.id + ': pausing H.264 decoder after repeated failures until config changes');
      }
      s.configBad = true;
      return;
    }
    say(s, 'b');
  }
  // the decoder for the config there is (none without one): whether there is one now
  function startDecoder(s) {
    stopDecoder(s);
    if (!s.config || s.closed || !hasVideoDecoder || s.configBad) return false;
    const gen = ++s.gen;
    let d = null;
    try {
      d = new VideoDecoder({
        output: (frame) => {
          if (gen !== s.gen || s.closed) return frame.close();
          s.decodedSinceStart++;
          s.failStreak = 0;
          s.configBad = false;
          const ts = frame.timestamp;
          while (s.inside.length && s.inside[0] <= ts) s.inside.shift();
          const meta = s.arrivals.get(ts);
          if (meta) s.arrivals.delete(ts);
          for (const k of s.arrivals.keys()) {
            if (k < ts) s.arrivals.delete(k);
            else break;
          }
          const now = performance.now();
          presentDecoded(s, {
            ts,
            frame,
            w: frame.displayWidth,
            h: frame.displayHeight,
            arrived: meta ? meta.arrived : now,
            base: meta ? meta.base : now - ts / 1000,
            immediate: meta ? meta.immediate : false,
          });
        },
        error: (e) => {
          if (gen !== s.gen || s.closed) return;
          console.warn('stream ' + s.id + ': the H.264 decoder failed', e);
          decoderFailed(s);
        },
      });
      d.configure(s.config);
      s.decoder = d;
      s.needKey = true;
      return true;
    } catch (e) {
      if (d) { try { d.close(); } catch (_) {} }
      console.warn('stream ' + s.id + ': no H.264 decoder', e);
      s.failStreak++;
      if (s.failStreak >= MAX_DECODER_FAIL_STREAK) {
        if (!s.configBad) {
          console.warn('stream ' + s.id + ': pausing H.264 decoder after repeated failures until config changes');
        }
        s.configBad = true;
      }
      return false;
    }
  }
  function stopDecoder(s) {
    if (s.decoder) {
      try { s.decoder.close(); } catch (e) {}
      s.decoder = null;
    }
    s.gen++;
    s.decodedSinceStart = 0;
    let maxDropped = -Infinity;
    for (const t of s.inside) if (t > maxDropped) maxDropped = t;
    for (const f of s.paced) if (f.ts > maxDropped) maxDropped = f.ts;
    if (maxDropped > -Infinity) say(s, 'd ' + num(maxDropped));
    s.inside = [];
    resetPace(s);
    s.needKey = true;
  }
  H.streamOpen = () => {
    const id = ++nextStream;
    streams.set(id, { id, events: [], eventsHead: 0, brokenPending: false, decoded: [], inside: [], paced: [],
      arrivals: new Map(), samples: [], lows: [], holdMs: 0, lastArrivalMs: -Infinity, backlogSince: null, lastCatchUp: -Infinity, paceRaf: 0,
      drawnThisFrame: false, gen: 0, needKey: true, decodedSinceStart: 0, failStreak: 0, configBad: false,
      configKey: null, decoder: null, config: null, tex: null, shown: null, closed: false,
      jpegs: Promise.resolve() });
    return id;
  };
  H.streamH264 = (id, avcc, w, h) => {
    const s = streams.get(id);
    if (!s) return;
    const a = new Uint8Array(avcc);
    const hex = (b) => b.toString(16).padStart(2, '0');
    let avccHex = '';
    for (let i = 0; i < a.length; i++) avccHex += hex(a[i]);
    const nextKey = a.length >= 4 && a[0] === 1 ? `${w}x${h}:${avccHex}` : null;
    const changed = nextKey !== s.configKey;
    s.configKey = nextKey;
    s.config = nextKey
      ? { codec: 'avc1.' + hex(a[1]) + hex(a[2]) + hex(a[3]), description: a.slice(), codedWidth: w, codedHeight: h,
          optimizeForLatency: true }
      : null;
    // Only reset the consecutive-failure breaker when the config actually changes; senders such as
    // X11/Android resend an identical config on every keyframe request, which must not bypass the cap.
    if (changed) {
      s.failStreak = 0;
      s.configBad = false;
    }
    // the sender's next frame after a config is a key frame
    if (!s.config || s.configBad) stopDecoder(s);
    else startDecoder(s);
  };
  H.streamFrame = (id, data, key, ts) => {
    const s = streams.get(id);
    if (!s) return;
    if (s.decoder && s.decoder.state === 'closed') {
      decoderFailed(s);
    }
    if (!s.decoder) {
      if (!key || !s.config || s.configBad || !startDecoder(s)) return say(s, 'd ' + num(ts));
    }
    if (s.needKey && !key) return say(s, 'd ' + num(ts));
    s.needKey = false;
    const arrived = performance.now();
    const obs = observeArrival(s, ts, arrived);
    s.arrivals.set(ts, { arrived, base: obs.base, immediate: obs.immediate });
    try {
      s.inside.push(ts);
      s.decoder.decode(new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp: ts, data: new Uint8Array(data) }));
    } catch (e) {
      // not a frame it takes: the next key frame asked for
      s.inside = s.inside.filter((t) => t !== ts);
      s.arrivals.delete(ts);
      say(s, 'd ' + num(ts));
      decoderFailed(s);
      return;
    }
    // a decoder that holds frames back would wait for more while the sender waits: with two inside, the older taken
    if (s.inside.length >= 2) say(s, 'd ' + num(s.inside.shift()));
  };
  H.streamFlush = (id, drain) => {
    const s = streams.get(id);
    if (!s || s.closed) return;
    // Reset the consecutive-failure breaker so an explicit reopen/flush can retry the same config
    // after transient GPU/decoder unavailability while preserving the last shown picture (`s.shown`).
    s.failStreak = 0;
    s.configBad = false;
    if (!drain) stopDecoder(s);
  };
  H.streamJpeg = (id, data, ts) => {
    const s = streams.get(id);
    if (!s) return;
    const blob = new Blob([new Uint8Array(data)], { type: 'image/jpeg' });
    // (in the order they came, each decoded off the page's thread)
    s.jpegs = s.jpegs.then(() => createImageBitmap(blob).then((bmp) => {
      if (s.closed) return bmp.close();
      s.decoded.push({ ts, frame: bmp, w: bmp.width, h: bmp.height });
      say(s, `f ${num(ts)} ${bmp.width} ${bmp.height}`);
    }, () => say(s, 'd ' + num(ts))));
  };
  H.streamNext = (id) => {
    const s = streams.get(id);
    if (!s || s.eventsHead >= s.events.length) return '';
    const e = s.events[s.eventsHead++];
    if (s.eventsHead === s.events.length) {
      s.events.length = 0;
      s.eventsHead = 0;
    } else if (s.eventsHead >= 64 && s.eventsHead * 2 >= s.events.length) {
      s.events = s.events.slice(s.eventsHead);
      s.eventsHead = 0;
    }
    if (e === 'b') s.brokenPending = false;
    return e;
  };
  // The last shown frame stays until replaced or closed, so a lost GL texture can be made again even if the sender
  // has stopped sending frames. This is one ImageBitmap or VideoFrame per open stream.
  function uploadStream(s) {
    if (!s.shown) return;
    if (activeBackendKind === 'webgpu') {
      if (isWgpuActive()) wgpuUploadStream(s);
      return;
    }
    const gl = mainGl();
    if (!gl || gl.isContextLost()) return;
    if (!s.tex) {
      s.tex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, s.tex);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    }
    gl.bindTexture(gl.TEXTURE_2D, s.tex);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, s.shown);
    s.gamutP3 = (gl.unpackColorSpace === 'display-p3') ? 1 : 0;
  }
  H.streamShow = (id, ts) => {
    const s = streams.get(id);
    if (!s) return;
    const at = s.decoded.findIndex((f) => f.ts === ts);
    if (at < 0) return;
    const f = s.decoded[at];
    // it, and those decoded before it passed over
    s.decoded = s.decoded.filter((g) => {
      if (g.ts > ts) return true;
      if (g !== f) g.frame.close();
      return false;
    });
    if (s.shown) s.shown.close();
    s.shown = f.frame;
    // (what a window beside the page holds of it uploaded again as it next draws it: slotTex)
    s.shownGen = (s.shownGen || 0) + 1;
    streamShows++;
    uploadStream(s);
  };
  H.streamClose = (id) => {
    const s = streams.get(id);
    if (!s) return;
    stopDecoder(s);
    s.closed = true;
    s.events.length = 0;
    s.eventsHead = 0;
    s.brokenPending = false;
    for (const f of s.decoded) f.frame.close();
    s.decoded = [];
    if (s.shown) s.shown.close();
    if (s.wgpuTex) { destroyWgpuTex(s.wgpuTex); s.wgpuTex = null; s.wgpuView = null; }
    if (s.tex) {
      const g = mainGl();
      if (g) g.deleteTexture(s.tex);
    }
    streams.delete(id);
    streamShows++;
    slotsForget(STREAM_TEX + id);
  };

  // ---- text ----
  const seg = new Intl.Segmenter(undefined, { granularity: 'grapheme' });
  const mctx = document.createElement('canvas').getContext('2d');
  // widths the canvas measured, at most ADV_MOST across fontStates: bounded so long-lived pages never leak
  const ADV_MOST = 16384;
  const FONT_STATES_MOST = 512;
  const WORD_CACHE_MAX = 64;
  const fontStates = new Map();
  const fontMetricsCache = new Map();
  const faceColorState = new Map();
  let advTotal = 0;
  let boundsGen = 0;
  const styleKeys = new Map();
  const ASCII_STRS = Array.from({ length: 128 }, (_, i) => String.fromCharCode(i));
  const entries = [];
  let generation = 0;
  // the glyph drawn last (H.glyph), its picture until it is put in the atlas (H.glyphPut)
  let held = null;
  // Glyphs the app asked to have drawn ahead (H.glyphsAhead, hostapi's glyphs_ahead): drawn in the page's idle time,
  // between frames, never in one, and kept here till H.glyph takes them (each taken once) or text changes. Bounded in
  // count and bytes: once full the oldest drawn is let go of for the next (not asked again: none drawn twice).
  const GLYPH_AHEAD_MAX_ENTRIES = 2048;
  const GLYPH_AHEAD_MAX_BYTES = 8 * 1024 * 1024;
  const GLYPH_AHEAD_QUEUE_MAX = 2048;
  // (a slice begins no glyph once 32 are drawn or 5 ms have gone since it started; the one being drawn may run past)
  const GLYPH_AHEAD_SLICE = 32;
  const GLYPH_AHEAD_SLICE_MS = 5;
  const GLYPH_AHEAD_MIN_IDLE_MS = 3;
  const GLYPH_AHEAD_RETRY_MS = 120;
  // (how much of a display frame the page's own work and glyphs drawn ahead after it may take together)
  const GLYPH_AHEAD_FRAME_SHARE = 0.5;
  const GLYPH_AHEAD_QUIET_MS = 120;
  const GLYPH_AHEAD_WHEEL_MS = 150;
  // key -> { e, r: rasterizeGlyph's, bgen, dpr, gen }: what it was drawn under, checked as it is taken
  const aheadCache = new Map();
  let aheadBytes = 0;
  // keys still to draw, in the order asked (a Set: each once, and one drawn now forgotten here, H.glyph)
  const aheadQueue = new Set();
  let aheadIdle = 0, aheadTimer = 0, glyphAheadWheelUntil = 0, aheadVisible = null;
  // where a glyph is drawn to be read back: one canvas, grown and never shrunk, each glyph drawn in its top left
  // corner and only that much of it cleared and read. Sizing it to each glyph (as till 2026-11-17) gave the canvas a
  // new backing store per glyph: on a phone's CPU an issue's page of Han opened in one 300 ms frame, two thirds of it
  // that (clearRect 138 ms, getImageData 36 ms of a 4x slowed Chrome).
  const rc = document.createElement('canvas');
  const rctx = rc.getContext('2d', { willReadFrequently: true });
  rc.width = rc.height = 0;
  // a canvas's font set only as it changes: the setter parses the CSS font each time, set or not (mctxFont, rctxFont:
  // what each was last set to; forgotten as a face comes or goes, so the new one is found)
  let mctxFont = '', rctxFont = '';
  const setMFont = (f) => { if (f !== mctxFont) { mctx.font = f; mctxFont = f; } };
  // the faces given (faceAdd, hostapi's style.pion), loaded: each a family of its own ahead of the place's own
  const faces = new Set();
  // the face a style is set in: the one it names; else code's (style bit 2), what people wrote's (bit 16), the app's
  // words' (not the serif face's); 0 none
  const faceOf = (style) => {
    const f = (style >> 8) & 31;
    if (f) return faces.has(f) ? f : 0;
    if (style & 2) return faces.has(3) ? 3 : 0;
    if (style & 4) return 0;
    if (style & 16 && faces.has(2)) return 2;
    return faces.has(1) ? 1 : 0;
  };
  // style: 1 slanted, 2 the code face; 64 a CJK face's marks narrow among Latin letters (hostapi's 00_init_order.pion
  // style_proportional): the face loaded again with pwid (a canvas has no font-feature-settings), once asked for;
  // 32 digits all one width (style_tabular): the face loaded again with tnum (with pwid too where both are asked,
  // tabCopy), ahead of the rest, once asked for (what it has not, the CJK companions' marks, from the ones after it)
  // what each face falls back to for a character it has none of (H.faceSetFallback): that face's family right after
  // its own, before the page's own; only while it is loaded. The canvas measures a line by the first family's box, so
  // lines keep the face's own metrics.
  const faceFallback = new Map();
  const fallbackOf = (f) => {
    const fb = faceFallback.get(f) || 0;
    return fb > 0 && fb !== f && faces.has(fb) ? `"mbface${fb}", ` : '';
  };
  const font = (size, weight, style) => {
    const own = style & 2 ? MONO : style & 4 ? SERIF : FAMILY;
    const f = faceOf(style);
    const tab = f && style & 32 ? tabCopy(style) : null;
    const tnum = tab && tabFace(f, tab) ? `"mbface${f}${tab.suffix}", ` : '';
    const narrow = f && style & 64 && narrowFace(f) ? `"mbface${f}n", ` : '';
    const fb = f ? fallbackOf(f) : '';
    return `${style & 1 ? 'italic ' : ''}${weight} ${size}px ${f ? `${tnum}${narrow}"mbface${f}", ${fb}${own}` : own}`;
  };
  // each face's registered entries ({ src, weight, reg, narrow, tnum, tnumN: each a FontFace and its ligature
  // generation, *LigGen }) in registration order, and which faces are loaded with pwid (true) or being
  const faceFiles = new Map();
  const narrowFaces = new Map();
  // every FontFace made here, with what it was made of, for the worker drawing glyphs ahead to make its own (a FontFace
  // does not say its source, and is no other thread's): [id, family, src, descriptors, faceSays then]
  const faceMade = new WeakMap();
  // what a face says of itself that the page may set in place, and text is drawn by
  const faceSays = (f) => [f.family, f.style, f.weight, f.stretch, f.unicodeRange, f.variant, f.featureSettings,
    f.variationSettings, f.ascentOverride, f.descentOverride, f.lineGapOverride, f.sizeAdjust].join('|');
  let faceMadeNext = 1;
  const madeFace = (family, src, desc) => {
    const ff = new FontFace(family, src, desc);
    faceMade.set(ff, [faceMadeNext++, family, src, desc, faceSays(ff)]);
    return ff;
  };
  // A face's tabular copies: its whole files with tnum (style & 32), or with tnum and pwid (style & 96, so neither the
  // narrow copy's marks nor the tabular digits are lost to the other where a face has both). Whole files, not the
  // digits alone (a unicode-range): a face's tnum also sets its punctuation round figures (Inter's , . : ; ( ) + - =
  // and more, 28 of printable ASCII, as Core Text sets them), and kerning and contextual alternates stay within a run.
  // `faces`: which faces are loaded so (true: drawn with; false: being loaded; null: none of its files would load so,
  // its digits kept one width by hand, tabShift). `cjk`: each face's CJK companions loaded so (tabCjkOnce).
  const TAB_COPIES = [
    { suffix: 't', feats: '"tnum" 1', kind: 2, faces: new Map(), cjk: new Map() },
    { suffix: 'tn', feats: '"tnum" 1, "pwid" 1', kind: 3, faces: new Map(), cjk: new Map() },
  ];
  const tabCopy = (style) => TAB_COPIES[style & 64 ? 1 : 0];
  // whether a style is set in its face's tabular copy: else its digits made one width by hand (shape's tabW,
  // rasterize's tabShift), as in the page's own font. A face with no tnum of its own then sets its digits as they are,
  // as Core Text, Pango and DirectWrite do with the feature asked of it.
  const tnumDrawn = (style) => {
    if (!(style & 32)) return false;
    const f = faceOf(style);
    return f !== 0 && tabCopy(style).faces.get(f) === true;
  };
  const tabDescriptors = (face, weight, tab) => {
    const d = faceDescriptors(face, weight);
    d.featureSettings = d.featureSettings ? `${d.featureSettings}, ${tab.feats}` : tab.feats;
    return d;
  };
  const tabFontFace = (face, entry, tab) => {
    try {
      return madeFace(`mbface${face}${tab.suffix}`, entry.src, tabDescriptors(face, entry.weight, tab));
    } catch {
      return null;
    }
  };
  // The tabular copies a face's file is loaded with (faceLoad): those the face is drawn with or was asked for, and for
  // an app's own faces (under FACE_TRY; not each face tried out in a list of them) the first, asked for or not. Figures
  // of one width stand on most first screens: a copy asked for by the first frame came a frame or more after it, and
  // every word on the page was shaped and drawn over for it.
  const tabsWith = (face) => TAB_COPIES.filter((tab, i) => tab.faces.has(face) || (i === 0 && face < FACE_TRY));
  // `entry`'s file loaded as each of `tabs`, held till they can be put in place with the face itself (tabsInstall):
  // [tab, its FontFace or null where it would not load so]. Never fails.
  const tabsLoad = (face, entry, tabs) => Promise.all(tabs.map((tab) => {
    const ff = tabFontFace(face, entry, tab);
    return ff ? ff.load().then(() => [tab, ff], () => [tab, null]) : [tab, null];
  }));
  // (none of the face's files put in place so yet, and this one not: kept by hand (null), till another's comes)
  const tabsInstall = (face, entry, loaded, gen, ligGen) => {
    for (const [tab, ff] of loaded) {
      if (ff && installEntryFace(face, entry, tab.kind, ff, gen, ligGen)) tab.faces.set(face, true);
      else if (tab.faces.get(face) === false) tab.faces.set(face, null);
    }
  };
  // a face's file loaded as a tabular copy onto its entry (resolves whether it was put in place)
  const tabEntry = (face, entry, tab, gen, ligGen) => {
    const ff = tabFontFace(face, entry, tab);
    if (!ff) return Promise.resolve(false);
    return ff.load().then(() => installEntryFace(face, entry, tab.kind, ff, gen, ligGen), () => false);
  };
  // A batch of a face's tabular copy settled: drawn with once any of its files was put in place (`took`), and the
  // words shaped again whenever any of them or of its CJK companions' (`more`) was, though another batch (a weight
  // that loaded first, faceLoad) made it drawn with before; none of a first batch's: kept by hand (null)
  const publishTab = (face, tab, gen, took, more) => {
    if ((faceCancelGen.get(face) || 0) !== gen) return;
    if (took) {
      if (tab.faces.get(face) !== true) tab.faces.set(face, true);
    } else if (tab.faces.get(face) === false) {
      tab.faces.set(face, null);
    }
    if (took || more) {
      repinOrder(face);
      textChanged();
      H.requestFrame();
    }
  };
  // a face's CJK companions (setCjkFace) in a tabular copy's family too, with its features (their own ranges and
  // weights kept): else, a face of its own having CJK marks, the copy's would stand before them
  const tabCjk = (face, tab, gen) => {
    const cjk = cjkFiles.get(face);
    return (cjk || []).map(([src, , desc]) => {
      const d = { ...desc };
      d.featureSettings = d.featureSettings ? `${d.featureSettings}, ${tab.feats}` : tab.feats;
      let ff;
      try {
        ff = madeFace(`mbface${face}${tab.suffix}`, src, d);
      } catch {
        return Promise.resolve(false);
      }
      return ff.load().then(() => {
        if ((faceCancelGen.get(face) || 0) !== gen || cjkFiles.get(face) !== cjk) return false;
        cjkLoaded.get(face).push(ff);
        document.fonts.add(ff);
        return true;
      }, () => false);
    });
  };
  // the same, loaded once for a face's companions as they are now (its `gen` and files): shared by every file of the
  // face that waits for them (faceLoad), by the copy asked for alone (tabFace) and by the companions set (setCjkFace),
  // whichever is first, so none is put in the page twice. Never fails: which of them were put in place.
  const tabCjkOnce = (face, tab, gen) => {
    const files = cjkFiles.get(face);
    if (!files) return Promise.resolve([]);
    const had = tab.cjk.get(face);
    if (had && had.gen === gen && had.files === files) return had.all;
    const all = Promise.all(tabCjk(face, tab, gen));
    tab.cjk.set(face, { gen, files, all });
    return all;
  };
  // drawn with once any of its files loaded so; a file of the face loaded later (faceLoad) is added as it comes
  const tabFace = (face, tab) => {
    const had = tab.faces.get(face);
    if (had !== undefined) return had === true;
    tab.faces.set(face, false);
    const gen = faceCancelGen.get(face) || 0;
    const ligGen = faceLigGen.get(face) || 0;
    const entries = [...(faceFiles.get(face) || [])];
    Promise.all([
      Promise.all(entries.map((entry) => tabEntry(face, entry, tab, gen, ligGen))),
      tabCjkOnce(face, tab, gen),
    ]).then(([took, more]) => {
      publishTab(face, tab, gen, took.some(Boolean), more.some(Boolean));
    }, () => {});
    return false;
  };
  const narrowFace = (face) => {
    const had = narrowFaces.get(face);
    if (had !== undefined) return had;
    narrowFaces.set(face, false);
    const gen = faceCancelGen.get(face) || 0;
    const ligGen = faceLigGen.get(face) || 0;
    const cjk = cjkFiles.get(face);
    const entries = [...(faceFiles.get(face) || [])];
    let added = false;
    const loads = entries.map((entry) => {
      const d = faceDescriptors(face, entry.weight);
      d.featureSettings = d.featureSettings ? `${d.featureSettings}, "pwid" 1` : '"pwid" 1';
      const ff = madeFace(`mbface${face}n`, entry.src, d);
      return ff.load().then(() => {
        if (installEntryFace(face, entry, 1, ff, gen, ligGen)) {
          repinOrder(face);
          added = true;
        }
      }, () => {});
    });
    for (const [src, , desc] of cjk || []) {
      const d = { ...desc };
      d.featureSettings = d.featureSettings ? `${d.featureSettings}, "pwid" 1` : '"pwid" 1';
      const ff = madeFace(`mbface${face}n`, src, d);
      // (a CJK companion's (setCjkFace) kept with it, gone as it goes; one of its files the system has not: the rest
      // narrow as they are)
      loads.push(ff.load().then(() => {
        if ((faceCancelGen.get(face) || 0) !== gen) return;
        if (cjkFiles.get(face) !== cjk) return;
        cjkLoaded.get(face).push(ff);
        document.fonts.add(ff);
        added = true;
      }, () => {}));
    }
    Promise.all(loads).then(() => {
      if ((faceCancelGen.get(face) || 0) !== gen) return;
      if (added) {
        narrowFaces.set(face, true);
        repinOrder(face);
        textChanged();
        H.requestFrame();
      } else if (narrowFaces.get(face) === false) {
        narrowFaces.set(face, true);
        textChanged();
        H.requestFrame();
      }
    }, () => {});
    return false;
  };
  const faceFile = (face, src, weight) => {
    if (!faceFiles.has(face)) faceFiles.set(face, []);
    const entry = {
      src, weight, reg: null, regLigGen: -1, narrow: null, narrowLigGen: -1, tnum: null, tnumLigGen: -1,
      tnumN: null, tnumNLigGen: -1, settled: false, settle: null,
    };
    faceFiles.get(face).push(entry);
    return entry;
  };
  // what was shaped and drawn before a face or the scale changed, forgotten (the app drops its glyphs as the
  // generation moves on)
  // (and the glyphs' keys with what they were of, as the app drops what it shaped by them: not here, which a face going
  // can reach in a frame whose text still holds keys, but before the next frame starts, textSweep)
  let keysStale = false;
  // (whether the generation was read since it last moved on: the app may have shaped by the keys under it, textSweep)
  let generationRead = false;
  const FACE_TRY = 7;
  const textChanged = () => {
    clearGlyphAhead();
    mctxFont = rctxFont = '';
    fontStates.clear();
    fontMetricsCache.clear();
    faceColorState.clear();
    advTotal = 0;
    boundsGen++;
    held = null;
    generation++;
    generationRead = false;
    keysStale = true;
  };
  // the faces falling back to `face` (H.faceSetFallback), which change with it: `whole` where one is not a face tried
  // out (every face's text changed), `tries` those tried out
  const fallbackDependents = (face) => {
    let whole = false;
    const tries = [];
    for (const [s, fb] of faceFallback) {
      if (fb !== face || s === face) continue;
      if (s < FACE_TRY) whole = true;
      else tries.push(s);
    }
    return { whole, tries };
  };
  const textChangedFor = (face) => {
    const deps = face > 0 && face < 32 ? fallbackDependents(face) : { whole: false, tries: [] };
    // (each face tried out falling back to it: its keys made anew, its colour glyphs asked again)
    for (const s of deps.tries) {
      nextFaceKeyGen(s);
      faceColorState.delete(s);
    }
    if (deps.whole) {
      textChanged();
      return;
    }
    if (face >= FACE_TRY && face < 32) {
      clearGlyphAhead();
      mctxFont = rctxFont = '';
      fontStates.clear();
      fontMetricsCache.clear();
      faceColorState.delete(face);
      advTotal = 0;
      boundsGen++;
      held = null;
      return;
    }
    textChanged();
  };
  // Between frames (each window's frame starts with it, resize): the glyphs' keys forgotten as text changed, or as
  // there came to be more than KEYS_MOST of them (each a glyph of a size, weight and style ever shaped: a page left
  // open on changing text grows them without end), the generation moved on so the app shapes what it shows again
  // (ui's text.pion text_arrive: the generation read as each frame starts). It moves on again as the keys are forgotten where
  // it was read since it moved on as the text changed: a face cleared in a frame (faceClear) moves it on there, the app
  // reads it at once (ui's faces.pion words_forgotten) and shapes again by the keys still here, which would be kept with that
  // generation and drawn next frame as other glyphs; unread (the scale changed as the frame starts), once is enough.
  const KEYS_MOST = 65536;
  function textSweep() {
    if (inFrame) return;
    if (!keysStale && entries.length <= KEYS_MOST) return;
    if (!keysStale || generationRead) textChanged();
    // (the keys given out again from 0: none drawn ahead is of the glyph its key will name)
    clearGlyphAhead();
    styleKeys.clear();
    entries.length = 0;
    keysStale = false;
  }
  const faceCancelGen = new Map();
  const faceLigGen = new Map();
  const faceKeyGen = new Map();
  const faceNoLig = new Set();
  const nextFaceCancelGen = (face) => {
    const g = (faceCancelGen.get(face) || 0) + 1;
    faceCancelGen.set(face, g);
    return g;
  };
  const nextFaceLigGen = (face) => {
    const g = (faceLigGen.get(face) || 0) + 1;
    faceLigGen.set(face, g);
    return g;
  };
  const nextFaceKeyGen = (face) => {
    if (face < FACE_TRY) return 0;
    const g = (faceKeyGen.get(face) || 0) + 1;
    faceKeyGen.set(face, g);
    return g;
  };
  // Maintain exact registration order of primary FontFaces in document.fonts, with CJK unicode-range companions last
  // (CSS last-wins priority).
  const repinOrder = (face) => {
    const pin = (f) => {
      if (f && (typeof document.fonts.has !== 'function' || document.fonts.has(f))) {
        document.fonts.delete(f);
        document.fonts.add(f);
      }
    };
    for (const e of faceFiles.get(face) || []) {
      pin(e.reg);
      pin(e.narrow);
      pin(e.tnum);
      pin(e.tnumN);
    }
    for (const cf of cjkLoaded.get(face) || []) pin(cf);
  };
  // Monotonically install a FontFace onto its registration entry (rejecting only after faceClear or when a newer
  // ligature generation is already installed on that entry). kind: 0 the face, 1 narrow (pwid), 2 tabular (tnum),
  // 3 tabular and narrow (TAB_COPIES).
  const ENTRY_SLOTS = [
    ['reg', 'regLigGen'], ['narrow', 'narrowLigGen'], ['tnum', 'tnumLigGen'], ['tnumN', 'tnumNLigGen'],
  ];
  const installEntryFace = (face, entry, kind, ff, cancelGen, ligGen) => {
    if ((faceCancelGen.get(face) || 0) !== cancelGen) return false;
    const [slot, genSlot] = ENTRY_SLOTS[kind];
    const cur = entry[slot];
    if (cur && entry[genSlot] >= ligGen) return false;
    if (cur) document.fonts.delete(cur);
    entry[slot] = ff;
    entry[genSlot] = ligGen;
    document.fonts.add(ff);
    return true;
  };
  // a face's descriptors: its weight (0: variable, all of them); the words' faces (1, 2) with Inter's single-storey a and
  // open digits, as the Mac's host sets them (apple_text.m face_font: cv11, ss01; a face without them is as it is)
  const faceDescriptors = (face, weight) => {
    const feats = [];
    if (face === 1 || face === 2) feats.push('"cv11" 1, "ss01" 1');
    if (faceNoLig.has(face)) feats.push('"calt" 0, "liga" 0, "clig" 0');
    return {
      weight: weight ? String(weight) : '1 1000',
      ...(feats.length ? { featureSettings: feats.join(', ') } : {}),
    };
  };
  // a face's file (`src`: a CSS url() or the file's bytes), for a weight (0: variable, all of them): drawn in once the
  // page has loaded it; answers whether it was put in place. The page is told as it settles (`invar:face` on `window`:
  // { face, weight, ok }, and the load's error when not ok), unless the face was let go of (faceClear) or superseded.
  const faceLoad = (face, src, weight) => {
    const gen = faceCancelGen.get(face) || 0;
    const ligGen = faceLigGen.get(face) || 0;
    let ff;
    try {
      ff = madeFace(`mbface${face}`, src, faceDescriptors(face, weight));
    } catch (error) {
      if ((faceCancelGen.get(face) || 0) === gen) {
        dispatchHostEvent('invar:face', { face, weight, ok: false, error });
      }
      return Promise.resolve(false);
    }
    let resolveLoad;
    const done = new Promise((r) => { resolveLoad = r; });
    const entry = faceFile(face, src, weight);
    entry.settle = (ok, error) => {
      if (entry.settled) return;
      entry.settled = true;
      if ((faceCancelGen.get(face) || 0) === gen) {
        dispatchHostEvent('invar:face', ok ? { face, weight, ok: true } : { face, weight, ok: false, error });
        resolveLoad(!!ok);
      } else {
        resolveLoad(false);
      }
    };
    // (its tabular copies with it, and put in place with it, so its words are shaped once: a copy first asked for here
    // is being loaded from now on. Every file waits for the face's CJK companions in those copies, whichever asked for
    // them. One that will not load leaves both to the face's other files, and to its next.)
    const tabs = tabsWith(face);
    for (const tab of tabs) if (!tab.faces.has(face)) tab.faces.set(face, false);
    const copies = Promise.all([tabsLoad(face, entry, tabs), ...tabs.map((tab) => tabCjkOnce(face, tab, gen))]);
    ff.load().then(() => copies).then(([loaded]) => {
      if ((faceCancelGen.get(face) || 0) !== gen) {
        entry.settle(false);
        return;
      }
      if ((faceLigGen.get(face) || 0) !== ligGen) return;
      if (!installEntryFace(face, entry, 0, ff, gen, ligGen)) {
        entry.settle(false);
        return;
      }
      tabsInstall(face, entry, loaded, gen, ligGen);
      repinOrder(face);
      faces.add(face);
      nextFaceKeyGen(face);
      textChanged();
      H.requestFrame();
      entry.settle(true);
    }, (error) => {
      if ((faceCancelGen.get(face) || 0) !== gen) {
        entry.settle(false);
        return;
      }
      if ((faceLigGen.get(face) || 0) !== ligGen) return;
      entry.settle(false, error);
    });
    return done;
  };
  const faceTaken = (face) => face > 0 && face < 32 && typeof FontFace === 'function';
  // a face's file (a URL)
  H.faceAdd = (face, url, weight) => {
    if (!faceTaken(face)) return false;
    faceLoad(face, `url(${JSON.stringify(url)})`, weight);
    return true;
  };
  // the same, the file's bytes given
  H.faceAddBytes = (face, data, weight) => {
    if (!faceTaken(face)) return false;
    faceLoad(face, data, weight);
    return true;
  };
  // the same, awaitable (a URL or the file's bytes): a page loads its faces before the program's first frame, none of
  // its words first drawn in another face
  H.faceAddAsync = (face, srcOrData, weight) => {
    if (!faceTaken(face)) return Promise.resolve(false);
    return faceLoad(face, typeof srcOrData === 'string' ? `url(${JSON.stringify(srcOrData)})` : srcOrData, weight);
  };
  // Per-face ligature toggle via FontFace featureSettings ("calt" 0, "liga" 0, "clig" 0): preloads replacement primary
  // FontFaces per registered entry (regular + narrow if active) and installs monotonically via installEntryFace
  // (preserving registration order via repinOrder, keeping mid-flight added entries and fallback entries on rejection).
  H.faceSetLigatures = (face, on) => {
    if (!(face > 0 && face < 32)) return;
    const noLig = !on;
    if (faceNoLig.has(face) === noLig) return;
    if (noLig) faceNoLig.add(face);
    else faceNoLig.delete(face);
    const files = faceFiles.get(face);
    if (!files || !files.length || typeof FontFace !== 'function') return;
    const gen = faceCancelGen.get(face) || 0;
    const ligGen = nextFaceLigGen(face);
    const hasNarrow = narrowFaces.has(face);
    const tabs = TAB_COPIES.filter((tab) => tab.faces.has(face));
    const snap = [...files];
    const ready = [];
    const loads = [];
    const liveLig = () => (faceCancelGen.get(face) || 0) === gen && (faceLigGen.get(face) || 0) === ligGen;
    for (const entry of snap) {
      const pending = !entry.settled;
      let ff;
      try {
        ff = madeFace(`mbface${face}`, entry.src, faceDescriptors(face, entry.weight));
      } catch (error) {
        if (pending && entry.settle && liveLig()) entry.settle(false, error);
        continue;
      }
      if (pending) {
        const copies = Promise.all([tabsLoad(face, entry, tabs), ...tabs.map((tab) => tabCjkOnce(face, tab, gen))]);
        ff.load().then(() => copies).then(([loaded]) => {
          if (!liveLig()) return;
          if (!installEntryFace(face, entry, 0, ff, gen, ligGen)) return;
          tabsInstall(face, entry, loaded, gen, ligGen);
          faces.add(face);
          repinOrder(face);
          nextFaceKeyGen(face);
          textChanged();
          H.requestFrame();
          if (!entry.settled && entry.settle) entry.settle(true);
        }, (error) => {
          if (!liveLig()) return;
          if (!entry.settled && entry.settle) entry.settle(false, error);
        });
      } else {
        loads.push(ff.load().then(() => { ready.push({ entry, kind: 0, ff }); }, () => {}));
      }
    }
    if (hasNarrow) {
      for (const entry of snap) {
        const d = faceDescriptors(face, entry.weight);
        d.featureSettings = d.featureSettings ? `${d.featureSettings}, "pwid" 1` : '"pwid" 1';
        let ff;
        try {
          ff = madeFace(`mbface${face}n`, entry.src, d);
        } catch {
          continue;
        }
        loads.push(ff.load().then(() => { ready.push({ entry, kind: 1, ff }); }, () => {}));
      }
    }
    for (const tab of tabs) {
      for (const entry of snap) {
        // (one not settled yet has its copies with it, above)
        if (!entry.settled) continue;
        const ff = tabFontFace(face, entry, tab);
        if (!ff) continue;
        loads.push(ff.load().then(() => { ready.push({ entry, kind: tab.kind, ff }); }, () => {}));
      }
    }
    if (!loads.length) return;
    Promise.all(loads).then(() => {
      if (!liveLig()) return;
      let swapped = 0;
      const tabSwapped = new Set();
      for (const { entry, kind, ff } of ready) {
        if (installEntryFace(face, entry, kind, ff, gen, ligGen)) {
          swapped++;
          tabSwapped.add(kind);
        }
      }
      if (!swapped) return;
      faces.add(face);
      repinOrder(face);
      if (hasNarrow && narrowFaces.get(face) === false) narrowFaces.set(face, true);
      for (const tab of tabs) {
        if (tabSwapped.has(tab.kind) && tab.faces.get(face) !== true) tab.faces.set(face, true);
      }
      nextFaceKeyGen(face);
      textChanged();
      H.requestFrame();
    });
  };
  // What face `face` falls back to for a character it has none of (@hostapi.face_set_fallback): `fallback` another
  // face (1..31), or 0 for none; what was shaped in `face` (and what falls back to it) shaped again.
  H.faceSetFallback = (face, fallback) => {
    if (!(face > 0 && face < 32)) return;
    const fb = fallback > 0 && fallback < 32 && fallback !== face ? fallback | 0 : 0;
    if ((faceFallback.get(face) || 0) === fb) return;
    if (fb) faceFallback.set(face, fb);
    else faceFallback.delete(face);
    nextFaceKeyGen(face);
    textChangedFor(face);
    H.requestFrame();
  };
  H.setHostAutospace = () => {};
  H.localFontInfo = () => '';
  // A face's CJK companion (@webpage.set_cjk_face): the system's CJK faces drawn, within the face's family, for the
  // CJK marks alone (its unicode-range: Han, kana, bopomofo, CJK punctuation, full-width forms; the Latin quotes and
  // dashes left to the face itself), each of the nine weights set in the one `step` heavier (a Latin face's 400 beside
  // a CJK face's 400 reads thin and grey), clamped to 100..900, by the families given (local names, the first the
  // system has) or else PingFang SC, Noto Sans CJK SC, Source Han Sans SC. With no face of the app's own given (faceAdd)
  // the face is taken for its CJK alone once any of them is there, the rest of the words in the page's own as before;
  // where none is, nothing changes. Asked again, what it set before goes first.
  const CJK_RANGE = 'U+2E80-2FDF, U+3000-303F, U+3040-30FF, U+3100-312F, U+3190-31FF, U+3400-4DBF, U+4E00-9FFF, ' +
    'U+F900-FAFF, U+FE30-FE4F, U+FF00-FFEF, U+20000-2FA1F';
  const CJK_FAMILIES = ['PingFang SC', 'Noto Sans CJK SC', 'Source Han Sans SC'];
  // each weight's names in the families' own files, the nearest first
  const CJK_WEIGHT_NAMES = {
    100: ['Thin', 'Ultralight', 'ExtraLight'], 200: ['ExtraLight', 'Ultralight', 'Thin'], 300: ['Light', 'DemiLight'],
    400: ['Regular', 'Normal'], 500: ['Medium'], 600: ['Semibold', 'SemiBold', 'Bold'], 700: ['Bold', 'Semibold'],
    800: ['Heavy', 'ExtraBold', 'Black'], 900: ['Black', 'Heavy'],
  };
  const cjkSrc = (families, weight) => {
    const out = [];
    for (const fam of families) {
      for (const name of CJK_WEIGHT_NAMES[weight]) {
        out.push(`local(${JSON.stringify(`${fam} ${name}`)})`);
        out.push(`local(${JSON.stringify(`${fam.replace(/ /g, '')}-${name}`)})`);
      }
      if (weight === 400) out.push(`local(${JSON.stringify(fam)})`);
    }
    return out.join(', ');
  };
  // each face's CJK files ([src, weight, descriptors], as faceFiles' for narrowFace) and the FontFaces put in the page
  const cjkFiles = new Map();
  const cjkLoaded = new Map();
  const cjkForget = (face) => {
    cjkFiles.delete(face);
    for (const tab of TAB_COPIES) tab.cjk.delete(face);
    for (const ff of cjkLoaded.get(face) || []) document.fonts.delete(ff);
    cjkLoaded.delete(face);
  };
  H.setCjkFace = (face, weightStep, families) => {
    if (!(face > 0 && face < 32) || typeof FontFace !== 'function') return false;
    const step = Number.isFinite(weightStep) ? Math.round(weightStep / 100) * 100 : 100;
    const fams = Array.isArray(families) && families.length ? families.map(String) : CJK_FAMILIES;
    cjkForget(face);
    const files = [];
    for (let w = 100; w <= 900; w += 100) {
      const drawn = Math.min(900, Math.max(100, w + step));
      files.push([cjkSrc(fams, drawn), w, { weight: String(w), unicodeRange: CJK_RANGE }]);
    }
    cjkFiles.set(face, files);
    const loaded = [];
    cjkLoaded.set(face, loaded);
    // (narrow or tabular already asked of the face: its CJK so too)
    const narrow = narrowFaces.has(face);
    const tabs = TAB_COPIES.filter((tab) => tab.faces.has(face));
    const load = (family, [src, , desc], more) => {
      const ff = madeFace(family, src, { ...desc, ...more });
      return ff.load().then(() => {
        if (cjkFiles.get(face) !== files) return false;
        document.fonts.add(ff);
        loaded.push(ff);
        return true;
      }, () => false);
    };
    Promise.all([
      ...files.map((f) => load(`mbface${face}`, f, {})),
      ...(narrow ? files.map((f) => load(`mbface${face}n`, f, { featureSettings: '"pwid" 1' })) : []),
      ...tabs.map((tab) => tabCjkOnce(face, tab, faceCancelGen.get(face) || 0).then((took) => took.some(Boolean))),
    ]).then((took) => {
      if (cjkFiles.get(face) !== files || !took.some((t) => t)) return;
      faces.add(face);
      textChanged();
      H.requestFrame();
    });
    return true;
  };
  H.faceClear = (face) => {
    nextFaceCancelGen(face);
    nextFaceLigGen(face);
    nextFaceKeyGen(face);
    const prevFiles = faceFiles.get(face);
    faceNoLig.delete(face);
    faceFiles.delete(face);
    if (prevFiles) {
      for (const entry of prevFiles) {
        if (!entry.settled && entry.settle) entry.settle(false);
      }
    }
    cjkForget(face);
    narrowFaces.delete(face);
    for (const tab of TAB_COPIES) tab.faces.delete(face);
    const hadFallback = faceFallback.delete(face);
    if (!faces.delete(face)) {
      if (hadFallback) textChangedFor(face);
      return;
    }
    const families = [`mbface${face}`, `mbface${face}n`, ...TAB_COPIES.map((tab) => `mbface${face}${tab.suffix}`)];
    for (const ff of [...document.fonts]) {
      if (families.includes(ff.family.replace(/"/g, ''))) document.fonts.delete(ff);
    }
    textChangedFor(face);
  };

  H.fontMetrics = (size, weight, style, out) => {
    const f = font(size, weight, style);
    let c = fontMetricsCache.get(f);
    if (c === undefined) {
      setMFont(f);
      // The font box is the first available font's. Probe H for its ink
      // ascent too, without making Latin-only pages load a Han fallback.
      const m = mctx.measureText('H');
      const a = m.actualBoundingBoxAscent;
      c = [m.fontBoundingBoxAscent, m.fontBoundingBoxDescent, Math.round(size * 1.42),
        Number.isFinite(a) && a > 0 ? a : -1];
      if (fontMetricsCache.size > 256) fontMetricsCache.clear();
      fontMetricsCache.set(f, c);
    }
    out[0] = c[0];
    out[1] = c[1];
    out[2] = c[2];
    // the Han font's: a canvas tells only the first face's box, so the font's own
    out[3] = c[0];
    out[4] = c[1];
    // lines as asked, not on whole pixels
    out[5] = 0;
  };
  // The font's cap height (an H's ink top over its baseline, as the canvas measures it), kept with its metrics; -1
  // where the canvas does not say (no actualBoundingBoxAscent).
  const capScratch = new Float64Array(6);
  H.fontCapHeight = (size, weight, style) => {
    const f = font(size, weight, style);
    let c = fontMetricsCache.get(f);
    if (c === undefined) {
      H.fontMetrics(size, weight, style, capScratch);
      c = fontMetricsCache.get(f);
      if (c === undefined) return -1;
    }
    return c[3];
  };

  const getStyleKeys = (size, weight, style) => {
    const f = faceOf(style);
    const fg = f >= FACE_TRY ? (faceKeyGen.get(f) || 0) : 0;
    const skKey = fg ? size + '\x01' + weight + '\x01' + style + '\x01' + fg : size + '\x01' + weight + '\x01' + style;
    let sk = styleKeys.get(skKey);
    if (sk === undefined) {
      sk = { ascii: new Int32Array(128).fill(-1), other: new Map() };
      styleKeys.set(skKey, sk);
    }
    return sk;
  };
  const textKeyAscii = (sk, cu, size, weight, style) => {
    let key = sk.ascii[cu];
    if (key < 0) {
      key = entries.length;
      entries.push({ c: ASCII_STRS[cu], size, weight, style });
      sk.ascii[cu] = key;
    }
    return key;
  };
  const textKeyOther = (sk, c, size, weight, style) => {
    let key = sk.other.get(c);
    if (key === undefined) {
      key = entries.length;
      entries.push({ c, size, weight, style });
      sk.other.set(c, key);
    }
    return key;
  };
  const textKey = (c, size, weight, style) => {
    const sk = getStyleKeys(size, weight, style);
    if (c.length === 1) {
      const cu = c.charCodeAt(0);
      if (cu < 128) return textKeyAscii(sk, cu, size, weight, style);
    }
    return textKeyOther(sk, c, size, weight, style);
  };
  H.textKey = textKey;

  const getFontState = (f) => {
    let fs = fontStates.get(f);
    if (fs !== undefined) {
      if (fontStates.size > 64) {
        fontStates.delete(f);
        fontStates.set(f, fs);
      }
      return fs;
    }
    if (fontStates.size >= FONT_STATES_MOST) {
      const oldKey = fontStates.keys().next().value;
      const old = fontStates.get(oldKey);
      fontStates.delete(oldKey);
      advTotal -= old.count;
    }
    fs = {
      asciiAdv: new Float64Array(128).fill(-1),
      charAdv: new Map(),
      pairAdv: new Map(),
      pairAdvNoLig: new Map(),
      wordAdv: new Map(),
      wordAdvNoLig: new Map(),
      prefixAdv: new Map(),
      prefixAdvNoLig: new Map(),
      tabW: -1,
      count: 0,
    };
    fontStates.set(f, fs);
    return fs;
  };
  const advReserve = (fs) => {
    if (advTotal < ADV_MOST) return;
    for (const [k, old] of fontStates) {
      if (old === fs) continue;
      fontStates.delete(k);
      advTotal -= old.count;
      if (advTotal < ADV_MOST) return;
    }
    const dropped = fs.wordAdv.size + fs.wordAdvNoLig.size + fs.prefixAdv.size + fs.prefixAdvNoLig.size;
    if (dropped > 0) {
      fs.wordAdv.clear();
      fs.wordAdvNoLig.clear();
      fs.prefixAdv.clear();
      fs.prefixAdvNoLig.clear();
      fs.count -= dropped;
      advTotal -= dropped;
      if (advTotal < ADV_MOST) return;
    }
    fs.asciiAdv.fill(-1);
    fs.charAdv.clear();
    fs.pairAdv.clear();
    fs.pairAdvNoLig.clear();
    fs.tabW = -1;
    advTotal -= fs.count;
    fs.count = 0;
  };
  const asciiWidth = (fs, cu) => {
    let w = fs.asciiAdv[cu];
    if (w < 0) {
      w = mctx.measureText(ASCII_STRS[cu]).width;
      advReserve(fs);
      fs.asciiAdv[cu] = w;
      fs.count++;
      advTotal++;
    }
    return w;
  };
  const charWidth = (fs, c) => {
    if (c.length === 1) {
      const cu = c.charCodeAt(0);
      if (cu < 128) return asciiWidth(fs, cu);
    }
    let w = fs.charAdv.get(c);
    if (w === undefined) {
      w = mctx.measureText(c).width;
      advReserve(fs);
      fs.charAdv.set(c, w);
      fs.count++;
      advTotal++;
    }
    return w;
  };
  const pairWidth = (fs, a, b, noLig) => {
    const map = noLig ? fs.pairAdvNoLig : fs.pairAdv;
    const pk = (a << 7) | b;
    let w = map.get(pk);
    if (w === undefined) {
      w = mctx.measureText(noLig ? String.fromCharCode(a, 0x200C, b) : String.fromCharCode(a, b)).width;
      advReserve(fs);
      map.set(pk, w);
      fs.count++;
      advTotal++;
    }
    return w;
  };
  const prefixWidth = (fs, s, noLig) => {
    const map = noLig ? fs.prefixAdvNoLig : fs.prefixAdv;
    let w = map.get(s);
    if (w === undefined) {
      w = mctx.measureText(s).width;
      advReserve(fs);
      map.set(s, w);
      fs.count++;
      advTotal++;
    }
    return w;
  };

  // digits all one width (style & 32, style_tabular) where no face's tabular copy is drawn (tnumDrawn: the page's
  // font, or a face whose copy has not loaded): a canvas has no font-variant-numeric, so each digit
  // advances as the widest of the ten and is drawn centred in it (rasterize)
  // (diagonal fractions, style & 128, hostapi style_diagonal_fractions: nothing a canvas can ask for, so its digits are
  // set as they are; its keys (textKey, with the whole style) stay apart from the same words' without it)
  const isDigit = (c) => c.length === 1 && c >= '0' && c <= '9';
  const tabWidth = (fs) => {
    if (fs.tabW < 0) {
      let m = 0;
      for (let d = 48; d <= 57; d++) {
        const w = asciiWidth(fs, d);
        if (w > m) m = w;
      }
      fs.tabW = m;
    }
    return fs.tabW;
  };
  // a cluster that is a CJK unified ideograph (its first code point: the basic block and extension A, the
  // compatibility ideographs, the supplementary planes' extensions)
  const han = (c) => {
    const cp = c.codePointAt(0);
    return (cp >= 0x3400 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x323AF);
  };
  // Verified against UAX #29 / V8 Intl.Segmenter: every code unit here is always a standalone grapheme cluster.
  const isSafeSingleCluster = (cu) =>
    (cu >= 0x20 && cu <= 0x7E) || cu === 0x0A || cu === 0x09 ||
    (cu >= 0x4E00 && cu <= 0x9FFF) || (cu >= 0x3400 && cu <= 0x4DBF) ||
    (cu >= 0x3000 && cu <= 0x3029) || (cu >= 0x3030 && cu <= 0x303F) ||
    (cu >= 0xFF01 && cu <= 0xFF60);
  const isSafeBlank = (cu) => cu === 0x20 || cu === 0x09 || cu === 0x0A || cu === 0x3000;
  // Verified against Unicode Emoji_Presentation / Extended_Pictographic: single BMP chars guaranteed monochrome.
  const mayBeColour = (c) => {
    if (c.length !== 1) return true;
    const cu = c.charCodeAt(0);
    if (cu >= 0x20 && cu <= 0x7E) return false;
    if (cu >= 0x3400 && cu <= 0x9FFF) return false;
    if (cu >= 0x3000 && cu <= 0x303F) return cu === 0x3030 || cu === 0x303D;
    if (cu >= 0x3041 && cu <= 0x30FF) return false;
    if (cu >= 0xFF01 && cu <= 0xFF60) return false;
    if (cu >= 0x00A0 && cu <= 0x024F) return cu === 0x00A9 || cu === 0x00AE;
    if (cu >= 0x2500 && cu <= 0x257F) return false;
    if (cu >= 0xAC00 && cu <= 0xD7A3) return false;
    return true;
  };

  let scratchCap = 256;
  let scratchCodes = new Uint16Array(scratchCap);
  let scratchCw = new Float64Array(scratchCap);
  let scratchXs = new Float64Array(scratchCap);
  let scratchAdvs = new Float64Array(scratchCap);
  const ensureScratch = (n) => {
    if (n <= scratchCap) return;
    while (scratchCap < n) scratchCap <<= 1;
    scratchCodes = new Uint16Array(scratchCap);
    scratchCw = new Float64Array(scratchCap);
    scratchXs = new Float64Array(scratchCap);
    scratchAdvs = new Float64Array(scratchCap);
  };
  // O(L) pairwise + whole-word-verified shaping for pure printable ASCII words (0x21..0x7E), falling back to exact
  // prefix measurement when a 3+-char ligature or contextual alternate makes wholeW diverge from pairwise sum.
  // Exact whenever no opposite-sign 3+-char contextual width deltas cancel to within tol inside a single ASCII token
  // (holds for standard kerning, Latin ligatures like fi/fl/ffi/ffl, and monospace programming ligatures).
  const shapeAsciiWord = (fs, wordStr, L, noLig, store) => {
    ensureScratch(L);
    for (let j = 0; j < L; j++) {
      const cu = wordStr.charCodeAt(j);
      scratchCodes[j] = cu;
      scratchCw[j] = asciiWidth(fs, cu);
    }
    const measStr = noLig ? wordStr.split('').join('\u200C') : wordStr;
    const wholeW = mctx.measureText(measStr).width;
    let acc = scratchCw[0];
    scratchXs[0] = 0;
    for (let j = 1; j < L; j++) {
      const pw = pairWidth(fs, scratchCodes[j - 1], scratchCodes[j], noLig);
      acc += pw - scratchCw[j - 1];
      scratchXs[j] = acc - scratchCw[j];
    }
    const tol = Math.max(1e-3, Math.abs(wholeW) * 1e-5);
    if (Math.abs(wholeW - acc) > tol) {
      scratchXs[0] = 0;
      for (let j = 1; j < L - 1; j++) {
        const pref = noLig ? measStr.slice(0, j * 2 + 1) : wordStr.slice(0, j + 1);
        scratchXs[j] = prefixWidth(fs, pref, noLig) - scratchCw[j];
      }
      scratchXs[L - 1] = wholeW - scratchCw[L - 1];
    }
    const dst = store ? new Float64Array(L) : scratchAdvs;
    for (let j = 0; j < L; j++) {
      const end = j + 1 < L ? scratchXs[j + 1] : wholeW;
      const d = end - scratchXs[j];
      dst[j] = d > 0 ? d : 0;
    }
    return dst;
  };
  const shapeSafeMixedWord = (fs, wordStr, L, noLig, store) => {
    ensureScratch(L);
    for (let j = 0; j < L; j++) {
      const cu = wordStr.charCodeAt(j);
      scratchCw[j] = cu < 128 ? asciiWidth(fs, cu) : charWidth(fs, wordStr[j]);
    }
    const measStr = noLig ? wordStr.split('').join('\u200C') : wordStr;
    scratchXs[0] = 0;
    let lastW = scratchCw[0];
    for (let j = 1; j < L; j++) {
      const pref = noLig ? measStr.slice(0, j * 2 + 1) : wordStr.slice(0, j + 1);
      lastW = prefixWidth(fs, pref, noLig);
      scratchXs[j] = lastW - scratchCw[j];
    }
    const dst = store ? new Float64Array(L) : scratchAdvs;
    for (let j = 0; j < L; j++) {
      const end = j + 1 < L ? scratchXs[j + 1] : lastW;
      const d = end - scratchXs[j];
      dst[j] = d > 0 ? d : 0;
    }
    return dst;
  };

  H.glyphInkBBox = (text, size, weight, style, out) => {
    if (!out || out.length < 7) return -1;
    if (!text.length) return 0;
    const cap = Math.floor(out.length / 7);
    const shaped = new Float64Array(4 * Math.min(text.length, cap + 1));
    const count = H.shape(text, size, weight, style, shaped);
    if (count < 0 || count > cap) return -1;
    for (let i = 0; i < count; i++) {
      const j = i * 4, k = i * 7;
      const start = shaped[j], len = shaped[j + 1];
      out[k] = start;
      out[k + 1] = len;
      out[k + 2] = shaped[j + 2];
      const cluster = text.slice(start, start + len);
      if (shaped[j + 3] < 0 || /^[\s\u0000-\u001f\u007f-\u009f]+$/.test(cluster)) {
        out.fill(0, k + 3, k + 7);
        continue;
      }
      const m = mctx.measureText(cluster);
      if (![m.actualBoundingBoxLeft, m.actualBoundingBoxRight,
            m.actualBoundingBoxAscent, m.actualBoundingBoxDescent].every(Number.isFinite)) return -1;
      out[k + 3] = -m.actualBoundingBoxLeft;
      out[k + 4] = -m.actualBoundingBoxAscent;
      out[k + 5] = m.actualBoundingBoxRight;
      out[k + 6] = m.actualBoundingBoxDescent;
    }
    return count;
  };

  H.shape = (text, size, weight, style, out) => {
    const len = text.length;
    if (len === 0) return 0;
    const f = font(size, weight, style);
    setMFont(f);
    const fs = getFontState(f);
    const sk = getStyleKeys(size, weight, style);
    const cap = out.length / 4;
    const noLig = (style & 8) !== 0;
    // (a face's tabular copy drawn: its figures' widths as the canvas measures them)
    const tab = (style & 32) !== 0 && !tnumDrawn(style);
    const tabW = tab ? tabWidth(fs) : 0;

    let allSafe = true;
    for (let i = 0; i < len; i++) {
      if (!isSafeSingleCluster(text.charCodeAt(i))) { allSafe = false; break; }
    }
    if (allSafe) {
      const wMap = noLig ? fs.wordAdvNoLig : fs.wordAdv;
      let k = 0;
      let i = 0;
      while (i < len && k < cap) {
        const cu = text.charCodeAt(i);
        if (isSafeBlank(cu)) {
          let adv = 0;
          let key = -1;
          if (cu !== 0x0A) {
            adv = cu < 128 ? asciiWidth(fs, cu) : charWidth(fs, text[i]);
            if (cu !== 0x20 && cu !== 0x09) key = textKeyOther(sk, text[i], size, weight, style);
          }
          const o = k * 4;
          out[o] = i;
          out[o + 1] = 1;
          out[o + 2] = adv;
          out[o + 3] = key;
          k++;
          i++;
          continue;
        }
        const w = i;
        let allAscii = cu >= 0x21 && cu <= 0x7E;
        let prevHan = cu >= 0x3400 && cu <= 0x9FFF;
        let j = i + 1;
        while (j < len) {
          const cj = text.charCodeAt(j);
          if (isSafeBlank(cj)) break;
          const curHan = cj >= 0x3400 && cj <= 0x9FFF;
          if (prevHan && curHan) break;
          if (cj < 0x21 || cj > 0x7E) allAscii = false;
          prevHan = curHan;
          j++;
        }
        const L = j - w;
        if (L === 1) {
          let adv = cu < 128 ? asciiWidth(fs, cu) : charWidth(fs, text[w]);
          if (adv < 0) adv = 0;
          if (tab && cu >= 48 && cu <= 57) adv = tabW;
          const key = cu < 128 ? textKeyAscii(sk, cu, size, weight, style) : textKeyOther(sk, text[w], size, weight, style);
          const o = k * 4;
          out[o] = w;
          out[o + 1] = 1;
          out[o + 2] = adv;
          out[o + 3] = key;
          k++;
          i = j;
          continue;
        }
        const wordStr = text.slice(w, j);
        const cacheable = L <= WORD_CACHE_MAX;
        let advs = cacheable ? wMap.get(wordStr) : undefined;
        if (advs === undefined) {
          advs = allAscii
            ? shapeAsciiWord(fs, wordStr, L, noLig, cacheable)
            : shapeSafeMixedWord(fs, wordStr, L, noLig, cacheable);
          if (cacheable) {
            advReserve(fs);
            wMap.set(wordStr, advs);
            fs.count++;
            advTotal++;
          }
        }
        const emitN = Math.min(L, cap - k);
        for (let m = 0; m < emitN; m++) {
          const cm = text.charCodeAt(w + m);
          let adv = advs[m];
          if (tab && cm >= 48 && cm <= 57) adv = tabW;
          const key = cm < 128 ? textKeyAscii(sk, cm, size, weight, style) : textKeyOther(sk, text[w + m], size, weight, style);
          const o = k * 4;
          out[o] = w + m;
          out[o + 1] = 1;
          out[o + 2] = adv;
          out[o + 3] = key;
          k++;
        }
        i = j;
      }
      return k;
    }

    const segs = [...seg.segment(text)];
    // the canvas says no more of a cluster than its width alone; within a word, a cluster starts where the word up
    // to and with it ends, less its own width: kerning moves it as the browser does, the spacing the browser trims
    // between CJK punctuation is trimmed, and the word ends where the canvas ends it (letters that join)
    const blank = (c) => /^\s+$/.test(c);
    const wMap = noLig ? fs.wordAdvNoLig : fs.wordAdv;
    let k = 0;
    let i = 0;
    while (i < segs.length && k < cap) {
      const s = segs[i];
      const c = s.segment;
      if (blank(c)) {
        let adv = 0;
        let key = -1;
        if (c !== '\n') {
          adv = charWidth(fs, c);
          if (c !== ' ' && c !== '\t') {
            key = (c.length === 1 && c.charCodeAt(0) < 128)
              ? textKeyAscii(sk, c.charCodeAt(0), size, weight, style)
              : textKeyOther(sk, c, size, weight, style);
          }
        }
        const o = k * 4;
        out[o] = s.index;
        out[o + 1] = c.length;
        out[o + 2] = adv;
        out[o + 3] = key;
        k++;
        i++;
        continue;
      }
      const w = i;
      let allAscii = c.length === 1 && c.charCodeAt(0) >= 0x21 && c.charCodeAt(0) <= 0x7E;
      let prevHan = han(c);
      let j = i + 1;
      while (j < segs.length) {
        const cj = segs[j].segment;
        if (blank(cj)) break;
        const curHan = han(cj);
        if (prevHan && curHan) break;
        if (cj.length !== 1 || cj.charCodeAt(0) < 0x21 || cj.charCodeAt(0) > 0x7E) allAscii = false;
        prevHan = curHan;
        j++;
      }
      const L = j - w;
      if (L === 1) {
        let adv = charWidth(fs, c);
        if (adv < 0) adv = 0;
        if (tab && isDigit(c)) adv = tabW;
        const key = (c.length === 1 && c.charCodeAt(0) < 128)
          ? textKeyAscii(sk, c.charCodeAt(0), size, weight, style)
          : textKeyOther(sk, c, size, weight, style);
        const o = k * 4;
        out[o] = s.index;
        out[o + 1] = c.length;
        out[o + 2] = adv;
        out[o + 3] = key;
        k++;
        i = j;
        continue;
      }
      const wordStr = text.slice(segs[w].index, segs[j - 1].index + segs[j - 1].segment.length);
      const cacheable = L <= WORD_CACHE_MAX;
      let advs = cacheable ? wMap.get(wordStr) : undefined;
      if (advs === undefined) {
        if (allAscii) {
          advs = shapeAsciiWord(fs, wordStr, L, noLig, cacheable);
        } else {
          ensureScratch(L);
          for (let m = 0; m < L; m++) scratchCw[m] = charWidth(fs, segs[w + m].segment);
          scratchXs[0] = 0;
          let lastW = scratchCw[0];
          let prefStr = segs[w].segment;
          for (let m = 1; m < L; m++) {
            prefStr = noLig ? prefStr + '\u200C' + segs[w + m].segment : text.slice(segs[w].index, segs[w + m].index + segs[w + m].segment.length);
            lastW = prefixWidth(fs, prefStr, noLig);
            scratchXs[m] = lastW - scratchCw[m];
          }
          const dst = cacheable ? new Float64Array(L) : scratchAdvs;
          for (let m = 0; m < L; m++) {
            const end = m + 1 < L ? scratchXs[m + 1] : lastW;
            const d = end - scratchXs[m];
            dst[m] = d > 0 ? d : 0;
          }
          advs = dst;
        }
        if (cacheable) {
          advReserve(fs);
          wMap.set(wordStr, advs);
          fs.count++;
          advTotal++;
        }
      }
      const emitN = Math.min(L, cap - k);
      for (let m = 0; m < emitN; m++) {
        const sm = segs[w + m];
        const cm = sm.segment;
        let adv = advs[m];
        if (tab && isDigit(cm)) adv = tabW;
        const key = (cm.length === 1 && cm.charCodeAt(0) < 128)
          ? textKeyAscii(sk, cm.charCodeAt(0), size, weight, style)
          : textKeyOther(sk, cm, size, weight, style);
        const o = k * 4;
        out[o] = sm.index;
        out[o + 1] = cm.length;
        out[o + 2] = adv;
        out[o + 3] = key;
        k++;
      }
      i = j;
    }
    return k;
  };

  H.atlasGeneration = () => {
    generationRead = true;
    return generation;
  };
  // (one atlas: colour glyphs in it with the others)
  H.atlasSize = (colour) => colour ? 0 : ATLAS;

  // A glyph key's horizontal quarter-pixel phase (bits 26..27: ui's text.pion glyph_col_sub), in pixels: how far right of
  // the whole pixel column its quad is put on a glyph at it is drawn (win_text.cpp's sub_dx, the same).
  const subDx = (sub) => sub === 1 ? 0.25 : sub === 2 ? -0.5 : sub === 3 ? -0.25 : 0;

  // `e`'s bounds, unscaled, and how far its ink is moved to stand in the widest digit's room (tabShift): once for each
  // state of the faces.
  function measureGlyph(e) {
    if (e.bgen === boundsGen) return;
    const f = font(e.size, e.weight, e.style);
    setMFont(f);
    const m = mctx.measureText(e.c);
    e.bl = m.actualBoundingBoxLeft;
    e.br = m.actualBoundingBoxRight;
    e.ba = m.actualBoundingBoxAscent;
    e.bd = m.actualBoundingBoxDescent;
    if (e.style & 32 && isDigit(e.c) && !tnumDrawn(e.style)) {
      const fs = getFontState(f);
      e.tabShift = (tabWidth(fs) - asciiWidth(fs, e.c.charCodeAt(0))) / 2;
    } else {
      e.tabShift = 0;
    }
    e.bgen = boundsGen;
  }
  // `e` drawn in black, a pixel round its bounds: its box (in `e`) and its picture, held for H.glyphPut (where it
  // goes in the atlas is the app's: hostapi's atlas.pion). Its ink drawn moved right by its phase (`fullKey`'s), and a
  // digit of words whose digits are one width (style & 32) by as much again as centres it in the widest's room; the
  // picture's edges on whole pixels round the ink so moved, so where it lands is never a pixel's rounding of its place
  // added to that.
  // What it draws and reads only, so a glyph drawn ahead (glyphAheadSlice) disturbs nothing H.glyph and H.glyphPut keep:
  // its bounds (the same at every phase) kept in `e`, the rest returned, nothing held and none of `e`'s box written
  // (applyGlyph does that as the glyph is taken). `{ empty: true }` where nothing is drawn.
  const GLYPH_EMPTY = Object.freeze({ empty: true, bytes: 0, scanned: -1 });
  function rasterizeGlyph(e, fullKey, ahead = false) {
    const sc = dpr;
    const sub = (fullKey >>> 26) & 7;
    measureGlyph(e);
    const shiftPx = e.tabShift * sc + (sub < 4 ? subDx(sub) : 0);
    const p = glyphPicture(rc, rctx, e.c, font(e.size * sc, e.weight, e.style), sc, shiftPx, e.bl, e.br, e.ba, e.bd, rctxFont);
    if (!p) return GLYPH_EMPTY;
    rctxFont = p.font;
    const { img, x0, y0 } = p;
    // (drawn ahead: whether it has colours read wherever its face's state might ask, the state left as it is till
    // the glyph is taken, glyphColour then, in the order the frames take them, as drawn now)
    let color = 0, scanned = -1;
    if (ahead) scanned = mayBeColour(e.c) || faceOf(e.style) > 0 ? scanColour(img) : 0;
    else color = glyphColour(e, () => scanColour(img));
    const t = glyphTrim(img);
    if (!t || t.img.width > 512 || t.img.height > 512) return scanned < 0 ? GLYPH_EMPTY : { empty: true, bytes: 0, scanned };
    const tw = t.img.width, th = t.img.height;
    return {
      empty: false, key: fullKey, img: t.img, pw: tw, ph: th, color, scanned,
      w: tw / sc, h: th / sc, ox: (x0 + t.dx) / sc, oy: (t.dy + y0) / sc, bytes: tw * th * 4,
    };
  }
  // The character or cluster `c` drawn in `font`, moved right by `shiftPx`, in the top left corner of the canvas `rc`
  // (`ctx` its context; grown to it, never shrunk) and read back: { img, x0, y0 (where its left and top are from the baseline's start, in
  // pixels), font (what the canvas's font is now) }; null where it has no size or is over 512 a side. `bl` `br` `ba`
  // `bd`: its bounds, unscaled. (Whole in itself, as glyphTrim, scanColour and mayBeColour are: the worker's too.)
  function glyphPicture(rc, ctx, c, font, sc, shiftPx, bl, br, ba, bd, fontNow) {
    // whole pixels each way from the baseline, so every glyph's baseline is
    // on a pixel row of its bitmap and glyphs on one line line up (two pixels of room: a canvas's antialiasing reaches
    // past the ink's bounds it says; the picture is trimmed to a pixel round its ink once drawn, glyphTrim)
    const pad = 2;
    const x0 = Math.floor(-bl * sc + shiftPx) - pad, x1 = Math.ceil(br * sc + shiftPx) + pad;
    const a = Math.ceil(ba * sc), d = Math.ceil(bd * sc);
    const pw = x1 - x0, ph = a + d + 2 * pad;
    // (larger than 512 a side once trimmed: none, glyphTrim's; a picture of 512 drawn with its room before then)
    if (pw <= 2 * pad || ph <= 2 * pad || pw > 512 + 2 * (pad - 1) || ph > 512 + 2 * (pad - 1)) return null;
    if (pw > rc.width || ph > rc.height) {
      // (grown by 64 px steps, to the largest glyph yet: a canvas sized anew forgets its state, set again here)
      rc.width = Math.max(rc.width, Math.ceil(pw / 64) * 64);
      rc.height = Math.max(rc.height, Math.ceil(ph / 64) * 64);
      fontNow = '';
      // drawn in black, as words are mostly dark on light: a canvas makes light words on nothing heavier (its text's
      // contrast and gamma for light ink), and words drawn from a white glyph were a sixth bolder than the Mac's app
      // draws them (Han and Latin alike: 328580 against 282186 of ink, white and black, at 24 px)
      ctx.fillStyle = '#000';
      ctx.textBaseline = 'alphabetic';
    }
    ctx.clearRect(0, 0, pw, ph);
    if (font !== fontNow) ctx.font = font;
    ctx.fillText(c, -x0 + shiftPx, pad + a);
    // (read back always: its picture trimmed to its ink, glyphTrim, and put in the atlas as read)
    return { img: ctx.getImageData(0, 0, pw, ph), x0, y0: -a - pad, font };
  }
  // drawn in black: a cluster with colours of its own (grey ones too: any pixel of some opacity not black) is an
  // emoji's
  const scanColour = (img) => {
    const data = img.data;
    for (let i = 0; i < data.length; i += 4) {
      if (data[i + 3] > 64 && (data[i] > 32 || data[i + 1] > 32 || data[i + 2] > 32)) return 1;
    }
    return 0;
  };
  // Whether `e`'s glyph is drawn in colours of its own: read (`scan`) where it may be (mayBeColour), or where its
  // face is not yet known to have none of that kind of character, the face's state (faceColorState) kept by it.
  function glyphColour(e, scan) {
    let needScan = mayBeColour(e.c);
    let colorFace = 0, colorBit = 0;
    if (!needScan) {
      colorFace = faceOf(e.style);
      if (colorFace > 0) {
        const st = faceColorState.get(colorFace) || 0;
        const cu = e.c.charCodeAt(0);
        const isAlnum = (cu >= 48 && cu <= 57) || (cu >= 65 && cu <= 90) || (cu >= 97 && cu <= 122);
        colorBit = isAlnum ? 1 : (cu >= 0x21 && cu <= 0x7E ? 0 : 2);
        if ((st & 4) !== 0 || (st & (colorBit || 1)) === 0) needScan = true;
      }
    }
    if (!needScan) return 0;
    const color = scan();
    if (colorFace > 0) {
      const prev = faceColorState.get(colorFace) || 0;
      faceColorState.set(colorFace, prev | colorBit | (color ? 4 : 0));
    }
    return color;
  }
  // A glyph drawn (rasterizeGlyph), now or ahead, made the one drawn last: its picture held for H.glyphPut and its box
  // in `e`, as H.glyph says it. (None drawn: its width 0, the rest of its box left as it was.)
  function applyGlyph(e, r) {
    if (r.empty) {
      held = null;
      e.w = 0;
      return;
    }
    held = { key: r.key, img: r.img, pw: r.pw, ph: r.ph, color: r.color };
    e.w = r.w;
    e.h = r.h;
    e.ox = r.ox;
    e.oy = r.oy;
    e.color = r.color;
  }

  // A glyph's picture `img` trimmed to its ink with a pixel of room round it (packages/host/native/glyph_trim.h, the
  // native hosts' the same): its middle its ink's, however unevenly the canvas's bounds and antialiasing left room
  // round it (ui's View::words_optical_ink centres words by their glyphs' pictures); what is drawn the same, moved by
  // whole pixels. The picture and where its left and top are from the old (-1 where its ink reached that edge: a pixel
  // of room added there); null where it has no ink.
  function glyphTrim(img) {
    const w = img.width, h = img.height, d = img.data;
    let top = h, bot = -1, lft = w, rgt = -1;
    for (let y = 0; y < h; y++) {
      const row = y * w * 4 + 3;
      let x = 0;
      while (x < w && d[row + x * 4] === 0) x++;
      if (x === w) continue;
      let x1 = w - 1;
      while (d[row + x1 * 4] === 0) x1--;
      if (top === h) top = y;
      bot = y;
      if (x < lft) lft = x;
      if (x1 > rgt) rgt = x1;
    }
    if (bot < 0) return null;
    const iw = rgt - lft + 1, ih = bot - top + 1, nw = iw + 2, nh = ih + 2;
    if (nw === w && nh === h && lft === 1 && top === 1) return { img, dx: 0, dy: 0 };
    const out = new ImageData(nw, nh);
    // For short rows a fresh view per scanline costs more than the copy.
    // Copy whole RGBA pixels unchanged, regardless of byte order.
    if (iw <= 64 && ih > 2 && d.byteOffset % 4 === 0) {
      const src = new Uint32Array(d.buffer, d.byteOffset, w * h);
      const dst = new Uint32Array(out.data.buffer, out.data.byteOffset, nw * nh);
      for (let y = 0; y < ih; y++) {
        let i = (y + top) * w + lft, j = (y + 1) * nw + 1;
        for (let x = 0; x < iw; x++) dst[j++] = src[i++];
      }
    } else {
      for (let y = 0; y < ih; y++) {
        const from = ((y + top) * w + lft) * 4;
        out.data.set(d.subarray(from, from + iw * 4), ((y + 1) * nw + 1) * 4);
      }
    }
    return { img: out, dx: lft - 1, dy: top - 1 };
  }

  H.glyph = (key, out) => {
    const e = key >= 0 ? entries[key & 0x03FFFFFF] : undefined;
    if (!e) {
      if (idleGlyphCacheOnly) {
        held = null;
        out[0] = -1;
        for (let i = 1; i < 8; i++) out[i] = 0;
        return;
      }
      for (let i = 0; i < 8; i++) out[i] = 0;
      return;
    }
    // (drawn ahead: taken, once, where what it was drawn under still holds; else drawn now, and not again ahead)
    let r = null;
    if (aheadCache.size !== 0) {
      const c = aheadCache.get(key);
      if (c !== undefined) {
        aheadCache.delete(key);
        aheadBytes -= c.r.bytes;
        if (c.faces !== null && (c.faces !== glyphFaces || !glyphFacesNow())) {
          // (the worker's, and the page's faces are others since: measured again too)
          e.bgen = -1;
        } else if (c.e === e && c.bgen === boundsGen && c.dpr === dpr && c.gen === generation) {
          r = c.r;
          // (its colour told now, by the face's state as this frame finds it: glyphColour)
          if (r.scanned >= 0) {
            const color = glyphColour(e, () => r.scanned);
            r = r.empty ? GLYPH_EMPTY : { ...r, color, scanned: -1 };
          }
        }
      }
    }
    if (r === null) {
      if (idleGlyphCacheOnly) {
        held = null;
        out[0] = -1;
        for (let i = 1; i < 8; i++) out[i] = 0;
        return;
      }
      if (aheadQueue.size !== 0) aheadQueue.delete(key);
      if (aheadSent.size !== 0) aheadSent.delete(key);
      if (idlePrewarmWaitAhead && aheadQueue.size === 0 && aheadSent.size === 0) resumeIdlePrewarmAfterAhead();
      r = rasterizeGlyph(e, key);
    }
    applyGlyph(e, r);
    out[0] = 0; out[1] = 0; out[2] = e.w || 0; out[3] = e.h || 0;
    out[4] = e.ox || 0; out[5] = e.oy || 0; out[6] = e.color || 0;
  };

  // Glyphs drawn ahead (hostapi's glyphs_ahead): only where the page has idle time to give (requestIdleCallback: not
  // Safari's), so a host without it is asked for none (host_web.pion asks glyphsAheadAble first).
  H.glyphsAheadAble = () => !stopped && typeof requestIdleCallback === 'function';
  // `n` keys (each a glyph key with its phase, as H.glyph takes it) to draw ahead. Never asks for a frame: what is drawn
  // waits for H.glyph.
  H.glyphsAhead = (keys, n) => {
    if (!H.glyphsAheadAble()) return;
    n = Math.min(n | 0, keys ? keys.length : 0);
    for (let i = 0; i < n && aheadQueue.size < GLYPH_AHEAD_QUEUE_MAX; i++) {
      const k = keys[i] | 0;
      // (bits 28 and up are no glyph key's: text.pion's keys are an index and a phase, bits 26..27)
      if ((k & ~0x0FFFFFFF) !== 0 || !entries[k & 0x03FFFFFF] || aheadCache.has(k) || aheadSent.has(k)) continue;
      aheadQueue.add(k);
    }
    glyphWorkerAsk();
    scheduleGlyphAhead(0);
  };
  // One drawn ahead kept, the oldest let go of first as far as it needs room (one over 8 MB alone not kept at all).
  // `faces`: of one the worker drew, the page's faces it was drawn with.
  const keepGlyphAhead = (key, e, r, faces = null) => {
    if (r.bytes > GLYPH_AHEAD_MAX_BYTES) return;
    while (aheadCache.size !== 0
      && (aheadCache.size >= GLYPH_AHEAD_MAX_ENTRIES || aheadBytes + r.bytes > GLYPH_AHEAD_MAX_BYTES)) {
      const old = aheadCache.keys().next().value;
      aheadBytes -= aheadCache.get(old).r.bytes;
      aheadCache.delete(old);
    }
    aheadCache.set(key, { e, r, bgen: boundsGen, dpr, gen: generation, faces });
    aheadBytes += r.bytes;
  };
  // Every glyph drawn ahead and asked for let go of, and the idle time or wait asked for called off: text changed (a
  // face, the scale, the keys given out anew), the atlas's generation moved on, or the host stopped.
  function clearGlyphAhead() {
    aheadCache.clear();
    aheadBytes = 0;
    aheadQueue.clear();
    glyphWorkerForget();
    if (aheadIdle) {
      if (typeof cancelIdleCallback === 'function') cancelIdleCallback(aheadIdle);
      aheadIdle = 0;
    }
    if (aheadTimer) {
      clearTimeout(aheadTimer);
      aheadTimer = 0;
    }
    if (aheadVisible) {
      document.removeEventListener('visibilitychange', aheadVisible);
      aheadVisible = null;
    }
    resumeIdlePrewarmAfterAhead();
  }
  // A hidden page draws nothing ahead: it waits to be seen again (one listener, gone as it is or as all is let go of).
  function glyphAheadWhenVisible() {
    if (aheadVisible) return;
    aheadVisible = () => {
      if (document.hidden) return;
      document.removeEventListener('visibilitychange', aheadVisible);
      aheadVisible = null;
      scheduleGlyphAhead(0);
    };
    document.addEventListener('visibilitychange', aheadVisible);
  }
  // Whether drawing `e` would ask a face's tabular (tnum) or narrow (pwid) copy to load (font: tabFace, narrowFace),
  // which shapes its words again and asks for a frame: left to the frame that draws it first.
  const fontVariantPending = (e) => {
    const f = faceOf(e.style);
    if (!f) return false;
    if ((e.style & 32) && tabCopy(e.style).faces.get(f) === undefined) return true;
    return (e.style & 64) !== 0 && narrowFaces.get(f) === undefined;
  };
  // (idle time asked for with no timeout: one given while the page scrolls would be taken from its frames; a wait
  // first where the page is busy, glyphAheadBusy)
  function scheduleGlyphAhead(delay) {
    if (stopped || aheadIdle || aheadTimer || aheadVisible || aheadQueue.size === 0) return;
    if (typeof requestIdleCallback !== 'function') return;
    if (delay > 0) {
      aheadTimer = setTimeout(() => {
        aheadTimer = 0;
        scheduleGlyphAhead(0);
      }, delay);
      return;
    }
    aheadIdle = requestIdleCallback(glyphAheadSlice);
  }
  // The page busy with what glyphs drawn ahead must not slow: a frame, a finger or button down, a wheel turned or a
  // frame shown in the last moments (a scroll, an animation), or the shaders being made ready. (A link made ahead in the
  // background is none of these where the browser links off this thread: it takes seconds to do them all, and the
  // glyphs waiting for each were still being drawn as the page was first scrolled.)
  // Every open window's (the one in place in these variables, the others' kept in their slots: winSave), and one not
  // in place outside a frame of its own is busy too.
  const glyphAheadBusy = (now) => {
    if (stopped || inFrame || winActive !== 0 || now < glyphAheadWheelUntil) return true;
    if (activePointers.size > 0 || now - lastPresentAt < GLYPH_AHEAD_QUIET_MS || (prewarmInFlight && !hasParallelExt()) || shaderWaitRaf
      || shaderDeferred) return true;
    if (!winsOpen) return false;
    for (let i = 0; i < MB_WINS; i++) {
      const s = wins[i];
      if (i === winActive || !s || s.closed) continue;
      if ((s.activePointers && s.activePointers.size > 0) || now - (s.lastPresentAt || 0) < GLYPH_AHEAD_QUIET_MS
        || (s.prewarmInFlight && !isParallelExt(s.extParallel)) || s.shaderWaitRaf || s.shaderDeferred) return true;
    }
    return false;
  };
  // ---- glyphs drawn ahead off this thread ----
  // Drawing a glyph and reading it back was the largest single part of a list's scrolling on a phone, ahead or not: it
  // took the light frames' time, and what those had not for came due in the frame that showed it. Where the browser has
  // a worker draw text (OffscreenCanvas, and FontFace there), what is asked ahead is drawn by one, with faces of its own
  // made of the same files; its pictures are kept as those drawn here in idle time are (keepGlyphAhead).
  // The same glyph as here, where the same face draws it. A face of the page's has the same characters there, being made
  // of the same file with the same descriptors: so the worker's are the page's own as they are now, in their order,
  // looked at as glyphs are given, as they come back and as they are shown (glyphFacesNow), and none is used where one
  // is not to be had there. A character none of them has is the system's, picked by the same font and browser, and by the language: so
  // of each block (glyphKind) one glyph the languages draw apart is drawn here too and held to the worker's to the byte,
  // and every glyph by its bounds, measured here as they would be to draw it; where either is not the same, the block is
  // drawn here, as before. What a system font may have one of and not the next (glyphWhole) is always drawn here.
  // What the worker runs, whole in itself but for what it is given.
  function glyphWorkerMain(glyphPicture, glyphTrim, scanColour) {
    const mctx = new OffscreenCanvas(1, 1).getContext('2d');
    const rc = new OffscreenCanvas(1, 1), rctx = rc.getContext('2d', { willReadFrequently: true });
    rctx.fillStyle = '#000';
    rctx.textBaseline = 'alphabetic';
    let mfont = '', rfont = '', ready = Promise.resolve();
    const made = new Map();
    const setFaces = ({ faces, use, lang }) => {
      for (const [id, family, src, desc] of faces) made.set(id, new FontFace(family, src, desc));
      if (lang && 'lang' in rctx) mctx.lang = rctx.lang = lang;
      return Promise.all(use.map((id) => made.get(id).load())).then(() => {
        self.fonts.clear();
        for (const id of use) self.fonts.add(made.get(id));
        for (const id of [...made.keys()]) if (!use.includes(id)) made.delete(id);
        mfont = rfont = '';
      });
    };
    // [its size, its left and top from the baseline's start, colours read (-1: not), its bounds] and its picture
    const drawOne = ([c, fm, fr, shiftPx, scan], sc) => {
      if (fm !== mfont) { mctx.font = fm; mfont = fm; }
      const m = mctx.measureText(c);
      const bounds = [m.actualBoundingBoxLeft, m.actualBoundingBoxRight, m.actualBoundingBoxAscent, m.actualBoundingBoxDescent];
      const p = glyphPicture(rc, rctx, c, fr, sc, shiftPx, ...bounds, rfont);
      if (!p) return [[0, 0, 0, 0, -1, ...bounds], null];
      rfont = p.font;
      const scanned = scan ? scanColour(p.img) : 0;
      const t = glyphTrim(p.img);
      if (!t || t.img.width > 512 || t.img.height > 512) return [[0, 0, 0, 0, scanned, ...bounds], null];
      return [[t.img.width, t.img.height, p.x0 + t.dx, p.y0 + t.dy, scanned, ...bounds], t.img.data];
    };
    const drawAll = ({ id, sc, glyphs }) => {
      const meta = [], px = [];
      let len = 0;
      for (const one of glyphs) {
        const [m, d] = drawOne(one, sc);
        meta.push(...m);
        if (d) { px.push(d); len += d.length; }
      }
      const all = new Uint8ClampedArray(len);
      let at = 0;
      for (const d of px) { all.set(d, at); at += d.length; }
      self.postMessage({ id, meta, px: all }, [all.buffer]);
    };
    // (one after another; whatever is thrown is said, and the page ends this worker then)
    self.onmessage = ({ data }) => {
      ready = ready.then(() => (data.use ? setFaces(data) : drawAll(data))).catch(() => self.postMessage({ failed: true }));
    };
  }
  // A message no larger than this, in glyphs and in what their pictures may take (glyphRoom): the worker answers it
  // whole, and the first in it are wanted first. What is with the worker in all: no more than may be kept.
  const GLYPH_WORKER_BATCH = 32, GLYPH_WORKER_BATCH_BYTES = 1 << 20;
  // about the most bytes the picture of `e` takes
  const glyphRoom = (e) => 4 * Math.min(512, Math.ceil(e.size * dpr * 1.25) + 4) ** 2;
  // null: not made yet; false: none to be had, or it failed
  let glyphWorker = null, glyphWorkerGen = -1;
  // the page's faces the worker was given, in their order, and whether they are the page's still, as they were made
  // (found the same, not looked at again in the app's own frame: it takes many glyphs, and nothing else of the page's
  // runs within it; anywhere else looked at each time)
  let glyphFaces = [], glyphFacesHeld = false;
  const glyphFacesNow = () => {
    if (inFrame && glyphFacesHeld) return true;
    let i = 0;
    for (const ff of document.fonts) {
      if (glyphFaces[i++] !== ff || faceMade.get(ff)[4] !== faceSays(ff)) return false;
    }
    if (i !== glyphFaces.length) return false;
    glyphFacesHeld = true;
    return true;
  };
  // Each message with the worker: id -> { gen, under, sc (what it is drawn under), list: [{ key, e, kind, probe }] }.
  // aheadSent: key -> the id of the message it is in, so a key let go of and asked again is the later message's alone.
  // One no longer here is not listened to when it comes back.
  const glyphBatches = new Map();
  // (what its pictures may take, id -> bytes and all of them together: till the worker has answered it, listened to or
  // not, as it draws one let go of all the same)
  const glyphBatchOut = new Map();
  let glyphBatchNext = 1, glyphBatchRoom = 0;
  const aheadSent = new Map();
  // whether a kind of glyph comes from the worker as it does from here: true, false, the id of the message that will
  // tell, or none where it is not known
  const glyphKindSame = new Map();
  // (one character of ASCII; or of what a Han face has all of: kana, the common Han, their stops and brackets, the full
  // width ASCII; or a Hangul syllable. A letter with a mark, a symbol, a cluster: a face may have one and not the next)
  const glyphWhole = (c) => {
    if (c.length !== 1) return false;
    const u = c.charCodeAt(0);
    return (u > 0x20 && u < 0x7F) || (u >= 0x4E00 && u <= 0x9FA5) || (u >= 0x3041 && u <= 0x3093) || (u >= 0x30A1 && u <= 0x30F6)
      || u === 0x30FC || (u >= 0x3001 && u <= 0x3002) || (u >= 0x300A && u <= 0x3011) || (u >= 0xFF01 && u <= 0xFF5E)
      || (u >= 0xAC00 && u <= 0xD7A3);
  };
  const glyphKind = (e) => {
    const u = e.c.charCodeAt(0);
    return `${e.weight}/${e.style}/${u < 0x7F ? 'l' : u >= 0xAC00 && u <= 0xD7A3 ? 'k' : u >= 0x4E00 && u <= 0x9FA5 ? 'h'
      : u >= 0x3041 && u <= 0x30FF ? 'n' : 'p'}`;
  };
  // (a bone, for Han; for the rest that the languages of Han set apart, one of its own; else the first asked for)
  const GLYPH_PROBES = { h: '\u9AA8', n: '\u3042', p: '\uFF0C' };
  // A message let go of: its keys still its own are given back (`again`: to be drawn after all), and the kinds it was
  // to tell of are not known.
  function glyphBatchEnd(id, again) {
    const batch = glyphBatches.get(id);
    glyphBatches.delete(id);
    for (const { key, kind, probe } of batch.list) {
      if (probe) {
        if (glyphKindSame.get(kind) === id) glyphKindSame.delete(kind);
      } else if (aheadSent.get(key) === id) {
        aheadSent.delete(key);
        if (again) aheadQueue.add(key);
      }
    }
  }
  function glyphWorkerForget(again = false) {
    for (const id of [...glyphBatches.keys()]) glyphBatchEnd(id, again);
    aheadSent.clear();
  }
  function glyphWorkerEnd(again = false) {
    if (glyphWorker) glyphWorker.terminate();
    glyphWorker = false;
    glyphWorkerForget(again);
    glyphBatchOut.clear();
    glyphBatchRoom = 0;
  }
  // What was with the worker drawn here after all.
  function glyphWorkerFailed() {
    if (!glyphWorker) return;
    glyphWorkerEnd(!stopped);
    scheduleGlyphAhead(0);
    resumeIdlePrewarmAfterAhead();
  }
  function glyphWorkerReady() {
    if (glyphWorker === false) return false;
    if (glyphWorker === null) {
      glyphWorker = false;
      if (typeof Worker !== 'function' || typeof OffscreenCanvas !== 'function' || typeof Blob !== 'function' ||
          H.env('INVAR_GLYPH_WORKER') === '0') return false;
      try {
        const src = `(${glyphWorkerMain})(${glyphPicture},${glyphTrim},${scanColour})`;
        const url = URL.createObjectURL(new Blob([src], { type: 'text/javascript' }));
        glyphWorker = new Worker(url);
        URL.revokeObjectURL(url);
        glyphWorker.onerror = (e) => { if (e.preventDefault) e.preventDefault(); glyphWorkerFailed(); };
        glyphWorker.onmessageerror = glyphWorkerFailed;
        glyphWorker.onmessage = ({ data }) => glyphWorkerDrew(data);
      } catch {
        glyphWorker = false;
        return false;
      }
    }
    if (glyphWorkerGen === boundsGen && glyphFacesNow()) return true;
    // the faces in the page as they are now, in their order; one not made here (a stylesheet's), or set otherwise since,
    // is not to be had there
    const use = [], faces = [], had = new Set(glyphFaces), now = [...document.fonts];
    for (const ff of now) {
      const made = faceMade.get(ff);
      if (!made || made[4] !== faceSays(ff)) { glyphWorkerEnd(true); return false; }
      use.push(made[0]);
      if (had.has(ff)) continue;
      let src = made[2];
      const url = typeof src === 'string' && /^url\((".*")\)$/.exec(src);
      if (url) src = `url(${JSON.stringify(new URL(JSON.parse(url[1]), document.baseURI).href)})`;
      faces.push([made[0], made[1], src, made[3]]);
    }
    glyphFaces = now;
    glyphWorkerGen = boundsGen;
    glyphWorkerForget(true);
    glyphKindSame.clear();
    glyphWorker.postMessage({ use, faces, lang: document.documentElement?.lang || '' });
    return true;
  }
  // Those waiting given to the worker, as far as there is room to keep them; the rest wait on (drawn here in idle time,
  // where the worker's are not the same). As the page's own window is in place alone: another's scale is not the one
  // glyphs are drawn ahead at.
  function glyphWorkerAsk() {
    if (aheadQueue.size === 0 || stopped || winActive !== 0 || !glyphWorkerReady()) return;
    let list = [], glyphs = [], room = 0;
    const send = () => {
      if (list.length === 0) return;
      const id = glyphBatchNext++;
      glyphBatches.set(id, { gen: boundsGen, under: generation, sc: dpr, list });
      glyphBatchOut.set(id, room);
      glyphBatchRoom += room;
      for (const { key, kind, probe } of list) {
        if (probe) glyphKindSame.set(kind, id);
        else aheadSent.set(key, id);
      }
      glyphWorker.postMessage({ id, sc: dpr, glyphs });
      list = [];
      glyphs = [];
      room = 0;
    };
    const one = (key, e, kind, probe) => {
      const need = glyphRoom(e), sub = (key >>> 26) & 7;
      if (list.length >= GLYPH_WORKER_BATCH || (room > 0 && room + need > GLYPH_WORKER_BATCH_BYTES)) send();
      room += need;
      list.push({ key, e, kind, probe });
      glyphs.push([e.c, font(e.size, e.weight, e.style), font(e.size * dpr, e.weight, e.style),
        sub < 4 ? subDx(sub) : 0, faceOf(e.style) > 0]);
    };
    const probed = new Set();
    for (const key of aheadQueue) {
      if (aheadCache.size + aheadSent.size + list.length >= GLYPH_AHEAD_MAX_ENTRIES
        || glyphBatchRoom + room > GLYPH_AHEAD_MAX_BYTES) break;
      const e = entries[key & 0x03FFFFFF];
      if (!e || fontVariantPending(e)) { aheadQueue.delete(key); continue; }
      // (a digit moved by hand to a width of its own, tabShift, is drawn here)
      if (!glyphWhole(e.c) || (e.style & 32 && isDigit(e.c) && !tnumDrawn(e.style))) continue;
      const kind = glyphKind(e), same = glyphKindSame.get(kind);
      if (same === false) continue;
      if (same === undefined && !probed.has(kind)) {
        probed.add(kind);
        one(0, { c: GLYPH_PROBES[kind.at(-1)] || e.c, size: e.size, weight: e.weight, style: e.style, bgen: -1 }, kind, true);
      }
      aheadQueue.delete(key);
      one(key, e, kind, false);
    }
    send();
  }
  // What the worker drew: kept, those still this message's, where they are as they would be drawn here.
  function glyphWorkerDrew({ id, meta, px, failed }) {
    if (failed) { glyphWorkerFailed(); return; }
    if (!glyphWorker) return;
    glyphBatchRoom -= glyphBatchOut.get(id);
    glyphBatchOut.delete(id);
    const batch = glyphBatches.get(id);
    if (!batch) {
      glyphWorkerAsk();
      resumeIdlePrewarmAfterAhead();
      return;
    }
    if (batch.gen === boundsGen && batch.sc === dpr && batch.under === generation && glyphFacesNow()) {
      let at = 0;
      batch.list.forEach(({ key, e, kind, probe }, i) => {
        const [w, h, ox, oy, scanned, ...bounds] = meta.slice(i * 9, i * 9 + 9), bytes = w * h * 4, sc = batch.sc;
        const from = at;
        at += bytes;
        if (!probe && (aheadSent.get(key) !== id || glyphKindSame.get(kind) !== true)) return;
        measureGlyph(e);
        // (a picture of its own memory: a part of the message's would hold the whole of it as long as it is kept)
        const r = w === 0 ? (scanned < 0 ? GLYPH_EMPTY : { empty: true, bytes: 0, scanned }) : {
          empty: false, key, img: new ImageData(px.slice(from, at), w, h), pw: w, ph: h, color: 0, scanned,
          w: w / sc, h: h / sc, ox: ox / sc, oy: oy / sc, bytes,
        };
        const same = e.bl === bounds[0] && e.br === bounds[1] && e.ba === bounds[2] && e.bd === bounds[3]
          && (!probe || glyphSame(rasterizeGlyph(e, 0, true), r));
        if (probe || !same) {
          glyphKindSame.set(kind, same);
          return;
        }
        aheadSent.delete(key);
        keepGlyphAhead(key, e, r, glyphFaces);
      });
    }
    // (those not kept wait again: asked again, or drawn here where their kind is not the same)
    glyphBatchEnd(id, true);
    glyphWorkerAsk();
    scheduleGlyphAhead(0);
    resumeIdlePrewarmAfterAhead();
  }
  const glyphSame = (a, b) => {
    if (a.empty !== b.empty || a.scanned !== b.scanned) return false;
    if (a.empty) return true;
    return a.pw === b.pw && a.ph === b.ph && a.ox === b.ox && a.oy === b.oy && a.img.data.every((v, i) => v === b.img.data[i]);
  };
  // One waiting drawn ahead, the first asked for; whether it was drawn, not there already.
  function glyphAheadOne() {
    const key = aheadQueue.values().next().value;
    aheadQueue.delete(key);
    const e = entries[key & 0x03FFFFFF];
    if (!e || aheadCache.has(key) || fontVariantPending(e)) return false;
    keepGlyphAhead(key, e, rasterizeGlyph(e, key, true));
    return true;
  }
  // A light frame just drawn (begun at `began`) leaves time: what a list scrolling asked ahead for the rows about to
  // come in is drawn in it, up to half a display frame in all. The browser gives a page that scrolls next to no idle
  // time, and glyphs left to the frame that shows them came by the dozen in one, which then missed its turn.
  function glyphAheadAfterFrame(began) {
    if (aheadQueue.size === 0 || stopped || winActive !== 0 || winsOpen || shaderWaitRaf || shaderDeferred
      || (prewarmInFlight && !hasParallelExt())) return;
    const until = began + framePeriod * GLYPH_AHEAD_FRAME_SHARE;
    while (aheadQueue.size !== 0 && performance.now() < until) glyphAheadOne();
    resumeIdlePrewarmAfterAhead();
  }
  function glyphAheadSlice(deadline) {
    aheadIdle = 0;
    if (stopped) return;
    if (typeof document !== 'undefined' && document.hidden) {
      glyphAheadWhenVisible();
      return;
    }
    const start = performance.now();
    glyphWorkerAsk();
    if (glyphAheadBusy(start)) {
      scheduleGlyphAhead(GLYPH_AHEAD_RETRY_MS);
      return;
    }
    let drawn = 0;
    while (drawn < GLYPH_AHEAD_SLICE && aheadQueue.size !== 0 && performance.now() - start < GLYPH_AHEAD_SLICE_MS
      && (!deadline || deadline.timeRemaining() >= GLYPH_AHEAD_MIN_IDLE_MS)) {
      if (glyphAheadOne()) drawn++;
    }
    // (idle time too short to draw any: asked again after a wait, not at every frame's idle moment)
    scheduleGlyphAhead(drawn === 0 ? GLYPH_AHEAD_RETRY_MS : 0);
    resumeIdlePrewarmAfterAhead();
  }
  // (what is drawn ahead and waits, for tests and the page's tools)
  H.glyphAheadStats = () => ({
    entries: aheadCache.size, bytes: aheadBytes, queued: aheadQueue.size, idle: aheadIdle !== 0, timer: aheadTimer !== 0,
  });

  // the glyph drawn last put in the atlas, its top left at x, y (y: its page, ATLAS down for each, and where on it)
  // (the atlas is the run's, one for every window: put in each open window's texture of it, and how far each page is
  // filled kept, for a window opened later to copy that much of the page's: slotAtlas)
  // (false where it did not reach `tex`: its context lost, no texture, or the upload threw. No getError after it: on
  // WebGL2 that is a synchronous round trip to the GPU process, CommandBufferHelper::Finish, and a put into the
  // immutable texStorage3D pages allocates nothing, so out of memory is read only where they are made, atlasMake)
  const putGlyph = (g, tex, x, y, src, premul) => {
    if (!tex || g.isContextLost() === true) return false;
    const page = Math.floor(y / ATLAS);
    g.bindTexture(g.TEXTURE_2D_ARRAY, tex);
    // Monochrome text glyphs are rasterized in pure black (#000) and sampled only by alpha, so premultiply is a no-op.
    // Only color glyphs (emoji) need UNPACK_PREMULTIPLY_ALPHA_WEBGL enabled during upload.
    // Atlas color glyphs stay in sRGB (the kind==3 shader converts sRGB->P3 once under P3 surfaces), so temporarily
    // reset unpackColorSpace to 'srgb' to avoid a double sRGB->P3 conversion when uploading ImageData.
    const needSrgbUnpack = 'unpackColorSpace' in g && g.unpackColorSpace !== 'srgb';
    const prevUnpackCs = needSrgbUnpack ? g.unpackColorSpace : null;
    if (needSrgbUnpack) {
      try { g.unpackColorSpace = 'srgb'; } catch {}
    }
    if (premul) g.pixelStorei(g.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);
    let ok = true;
    try {
      g.texSubImage3D(g.TEXTURE_2D_ARRAY, 0, x, y - page * ATLAS, page, held.pw, held.ph, 1, g.RGBA, g.UNSIGNED_BYTE,
        src);
    } catch (e) {
      ok = false;
    } finally {
      // (back as every other upload takes it: left on, it premultiplies the shapes' pieces too, segsUpload's floats
      // each times its four's last, and every icon after the first glyph drawn came out torn)
      if (premul) g.pixelStorei(g.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
      if (needSrgbUnpack) {
        try { g.unpackColorSpace = prevUnpackCs; } catch {}
      }
    }
    return ok;
  };
  // A glyph's put that did not reach every window's texture of the atlas (a context lost, no texture, or it threw):
  // what the app placed there holds nothing in one at least. The generation moves on, so every
  // glyph is drawn and put again in every window, this one with them, and a frame is asked for to do it. Asked once
  // however many are refused in a frame, and not again while no frame of that window has gone by with none refused:
  // where the frame drawn to put them back is refused too, it asks nothing more (apple_text.m, linux_text.c
  // put_refused). Kept for each window (frameBegins: the one whose frame is drawn).
  const refusals = [];
  const putRefused = () => {
    clearGlyphAhead();
    generation++;
    generationRead = false;
    const r = refusals[winActive] || (refusals[winActive] = { inFrame: 0, asked: false });
    r.inFrame++;
    if (r.asked) return;
    r.asked = true;
    H.requestFrame();
  };
  // A frame of the window in place begins (tick, tickSlot): one of its before it with none refused ends what was asked.
  const frameBegins = () => {
    glyphFacesHeld = false;
    const r = refusals[winActive];
    if (!r) return;
    if (!r.inFrame) r.asked = false;
    r.inFrame = 0;
  };
  // A window's atlas GL could not make (atlasMake: out of memory, or its context lost then) made again as a glyph or a
  // cover is next put, or on a timer (atlasWatch), at most every ATLAS_AGAIN_MS (each try reads GL's errors).
  const ATLAS_AGAIN_MS = 500;
  let atlasTriedAt = -Infinity;
  const atlasMissing = () => atlasContexts().some(([g, s]) => g && !g.isContextLost() && !(s ? s.atlasTex : atlasTex));
  // A window's atlas made where it had none: every glyph put again, in every window (what the others' hold was never
  // put in it), and a frame asked for to do it, whatever refusals asked before.
  const atlasRemade = () => {
    putRefused();
    H.requestFrame();
  };
  const atlasAgain = () => {
    if (!atlasMissing()) return;
    const now = performance.now();
    if (now - atlasTriedAt < ATLAS_AGAIN_MS) {
      atlasWatch();
      return;
    }
    atlasTriedAt = now;
    let made = false;
    for (const [g, s] of atlasContexts()) {
      if (!g || g.isContextLost() || (s ? s.atlasTex : atlasTex)) continue;
      const t = atlasMake(g, atlasPagesN);
      if (!t) continue;
      if (s) s.atlasTex = t;
      else atlasTex = t;
      made = true;
    }
    if (made) atlasRemade();
  };
  // (false where it is not in every window's texture: refused, putRefused)
  H.glyphPut = (key, x, y) => {
    if (!held || held.key !== key) return false;
    atlasAgain();
    const page = Math.floor(y / ATLAS);
    if (page < 0 || page >= atlasPagesN || x + held.pw > ATLAS || y - page * ATLAS + held.ph > ATLAS) {
      held = null;
      return false;
    }
    if (activeBackendKind === 'webgpu') {
      const ok = isWgpuActive() ? wgpuPutGlyph(x, y, held.img) : false;
      const pw = held.pw, ph = held.ph;
      held = null;
      if (!ok) { putRefused(); return false; }
      const used = atlasUsed[page];
      used[0] = Math.min(ATLAS, Math.max(used[0], x + pw));
      used[1] = Math.min(ATLAS, Math.max(used[1], y - page * ATLAS + ph));
      return true;
    }
    // (every window put in, one refused or not: the rest hold it as the main one does, and all are put again)
    const premul = !!held.color;
    let ok = putGlyph(gl, atlasTex, x, y, held.img, premul);
    if (winsOpen) {
      for (let i = 0; i < MB_WINS; i++) {
        const s = wins[i];
        if (i !== winActive && s && !s.closed && s.gl) {
          if (!putGlyph(s.gl, s.atlasTex, x, y, held.img, premul)) ok = false;
        }
      }
    }
    const pw = held.pw, ph = held.ph;
    held = null;
    if (!ok) {
      putRefused();
      return false;
    }
    const used = atlasUsed[page];
    used[0] = Math.min(ATLAS, Math.max(used[0], x + pw));
    used[1] = Math.min(ATLAS, Math.max(used[1], y - page * ATLAS + ph));
    return true;
  };

  // The picture of the glyph drawn last (H.glyph), as H.glyphPut would put it, into `out` as RGBA premultiplied (a
  // mask's colour its cover): what words' halo is blurred from (packages/ui/src/halo.pion). False where none is held or
  // `out` is short.
  H.glyphPicture = (key, out) => {
    if (!held || held.key !== key) return false;
    const n = held.pw * held.ph;
    if (out.length < n * 4) return false;
    const d = held.img.data;
    for (let i = 0; i < n * 4; i += 4) {
      const a = d[i + 3];
      if (held.color) {
        // (a colour glyph's own colours, premultiplied, as the atlas has them)
        out[i] = Math.round(d[i] * a / 255);
        out[i + 1] = Math.round(d[i + 1] * a / 255);
        out[i + 2] = Math.round(d[i + 2] * a / 255);
      } else {
        // (a mask, drawn in black: its colour its cover, as hostapi's glyph_picture says)
        out[i] = out[i + 1] = out[i + 2] = a;
      }
      out[i + 3] = a;
    }
    return true;
  };

  // Cover made by the app (a halo: `w` by `h`, a byte a pixel) put in the atlas at x, y (y: its page, ATLAS down for
  // each, and where on it), as a glyph's mask is (each pixel's colour its cover), in every open window's texture of it.
  // False, nothing put, where it is outside the pages the atlas has or `px` is short; false too where it did not reach
  // every window's texture (a context lost, no texture, or the upload threw: no getError, as for a glyph's, putGlyph),
  // the app asking again as where there was no room (halo.pion), as apple_text.m and
  // linux_text.c refuse one their queue had no memory for.
  let atlasPutBuf = null;
  let atlasPutU8 = null;
  let atlasPutU32 = null;
  H.atlasPut = (x, y, w, h, px) => {
    const page = Math.floor(y / ATLAS);
    if (w <= 0 || h <= 0 || x < 0 || page < 0 || page >= atlasPagesN || x + w > ATLAS || y - page * ATLAS + h > ATLAS) {
      return false;
    }
    const n = w * h;
    if (px.length < n) return false;
    if (!atlasPutU32 || n > atlasPutU32.length) {
      const maxCap = ATLAS * ATLAS;
      let cap = atlasPutU32 ? atlasPutU32.length : 1024;
      while (cap < n) cap *= 2;
      if (cap > maxCap) cap = maxCap;
      atlasPutBuf = new ArrayBuffer(cap * 4);
      atlasPutU8 = new Uint8Array(atlasPutBuf);
      atlasPutU32 = new Uint32Array(atlasPutBuf);
    }
    for (let i = 0; i < n; i++) {
      atlasPutU32[i] = ((px[i] & 0xff) * 0x01010101) >>> 0;
    }
    const rgba = atlasPutU8.subarray(0, n * 4);
    if (activeBackendKind === 'webgpu') {
      if (!isWgpuActive() || !wgpuAtlasPut(x, y, w, h, rgba)) return false;
      const used = atlasUsed[page];
      used[0] = Math.min(ATLAS, Math.max(used[0], x + w));
      used[1] = Math.min(ATLAS, Math.max(used[1], y - page * ATLAS + h));
      return true;
    }
    atlasAgain();
    const put = (g, tex) => {
      if (!tex || g.isContextLost() === true) return false;
      g.bindTexture(g.TEXTURE_2D_ARRAY, tex);
      try {
        g.texSubImage3D(g.TEXTURE_2D_ARRAY, 0, x, y - page * ATLAS, page, w, h, 1, g.RGBA, g.UNSIGNED_BYTE, rgba);
      } catch (e) {
        return false;
      }
      return true;
    };
    let ok = put(gl, atlasTex);
    if (winsOpen) {
      for (let i = 0; i < MB_WINS; i++) {
        const s = wins[i];
        if (i !== winActive && s && !s.closed && s.gl && !put(s.gl, s.atlasTex)) ok = false;
      }
    }
    if (!ok) return false;
    const used = atlasUsed[page];
    used[0] = Math.min(ATLAS, Math.max(used[0], x + w));
    used[1] = Math.min(ATLAS, Math.max(used[1], y - page * ATLAS + h));
    return true;
  };

  // The atlas's pages (one atlas: colour glyphs in it with the others; atlas_pages.h's cap, at least 2, at most 32 and
  // 128 MiB, and what the context takes). Each open window's context has its own texture of it: made `n` pages in all
  // of them or in none (two phases: every new texture made and the pages both have copied first, then each put in its
  // old one's place), what is put after this putting glyphs in them.
  const atlasContexts = () => {
    const out = [[gl, null]];
    if (winsOpen) {
      for (let i = 0; i < MB_WINS; i++) {
        const s = wins[i];
        if (i !== winActive && s && !s.closed && s.gl) out.push([s.gl, s]);
      }
    }
    return out;
  };
  H.atlasPagesMost = (colour) => {
    if (colour) return 1;
    const fit = Math.floor(128 * 1024 * 1024 / (ATLAS * ATLAS * 4));
    return Math.min(Math.max(2, Math.min(32, fit)), atlasLayersMost);
  };
  H.atlasPagesNow = (colour) => colour ? 1 : atlasPagesN;
  H.atlasPages = (colour, n) => {
    if (colour) return n === 1;
    if (n === atlasPagesN) return true;
    if (n < 1 || n > H.atlasPagesMost(false)) return false;
    if (activeBackendKind === 'webgpu') {
      if (!isWgpuActive() || !wgpuAtlasResizePages(n)) return false;
      atlasPagesN = n;
      atlasUsed.length = Math.min(atlasUsed.length, n);
      while (atlasUsed.length < n) atlasUsed.push([0, 0]);
      return true;
    }
    const keep = Math.min(n, atlasPagesN);
    const made = [];
    let ok = true;
    for (const [g, s] of atlasContexts()) {
      if (!g || g.isContextLost()) continue;
      const old = s ? s.atlasTex : atlasTex;
      const t = atlasMake(g, n);
      if (!t) {
        ok = false;
        break;
      }
      if (old && keep > 0) {
        const was = g.getParameter(g.READ_FRAMEBUFFER_BINDING);
        const fb = g.createFramebuffer();
        g.bindFramebuffer(g.READ_FRAMEBUFFER, fb);
        g.bindTexture(g.TEXTURE_2D_ARRAY, t);
        for (let i = 0; i < keep; i++) {
          g.framebufferTextureLayer(g.READ_FRAMEBUFFER, g.COLOR_ATTACHMENT0, old, 0, i);
          g.copyTexSubImage3D(g.TEXTURE_2D_ARRAY, 0, 0, 0, i, 0, 0, ATLAS, ATLAS);
        }
        g.bindFramebuffer(g.READ_FRAMEBUFFER, was);
        g.deleteFramebuffer(fb);
      }
      made.push([g, s, t, old]);
      if (g.getError() !== g.NO_ERROR) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      for (const [g, , t] of made) g.deleteTexture(t);
      return false;
    }
    let remade = false;
    for (const [g, s, t, old] of made) {
      if (s) s.atlasTex = t;
      else atlasTex = t;
      if (old) g.deleteTexture(old);
      else remade = true;
    }
    atlasPagesN = n;
    atlasUsed.length = Math.min(atlasUsed.length, n);
    while (atlasUsed.length < n) atlasUsed.push([0, 0]);
    // (a window that had none given one, empty: what the others' hold put again, atlasRemade)
    if (remade) atlasRemade();
    return true;
  };

  // ---- the platform's own text drawing ----
  // A 2D canvas drawn with fillText at the places Invar draws the same words, and the window's own picture read back
  // as it is drawn; both kept as PNG data URLs in window.__mbref for whoever drives the page (scripts/check-webgpu-core.mjs reads them).
  window.__mbref = {};
  let refCanvas = null, refCtx = null, refFrameName = null;
  const hex = (c) => '#' + (c & 0xffffff).toString(16).padStart(6, '0');
  H.refBegin = (w, h, s, bg) => {
    refCanvas = document.createElement('canvas');
    refCanvas.width = Math.round(w * s);
    refCanvas.height = Math.round(h * s);
    refCtx = refCanvas.getContext('2d');
    refCtx.fillStyle = hex(bg);
    refCtx.fillRect(0, 0, refCanvas.width, refCanvas.height);
    refCtx.scale(s, s);
  };
  H.refText = (text, size, weight, style, x, base, color, out) => {
    for (let i = 0; i < 5; i++) out[i] = 0;
    if (!refCtx) return;
    refCtx.font = font(size, weight, style);
    refCtx.fillStyle = hex(color);
    refCtx.textBaseline = 'alphabetic';
    refCtx.fillText(text, x, base);
    const m = refCtx.measureText(text);
    out[0] = m.width;
    out[1] = -m.actualBoundingBoxLeft;
    out[2] = -m.actualBoundingBoxAscent;
    out[3] = m.actualBoundingBoxRight;
    out[4] = m.actualBoundingBoxDescent;
  };
  H.refEnd = (name) => {
    if (!refCanvas) return false;
    window.__mbref[name] = refCanvas.toDataURL('image/png');
    refCanvas = refCtx = null;
    return true;
  };
  // the next frame drawn, read back before the browser shows it (a WebGL canvas keeps nothing after)
  H.refFrame = (name) => { refFrameName = name; return true; };

  // ---- input ----
  let imeActive = false, composing = false, compHasData = false;
  // Last applied caret anchor [x, y, h] and [x, y, h] deferred while composing so the browser's
  // OS IME candidate window stays anchored where composition started instead of chasing the
  // moving end of the preedit on every frame.
  let imeX = 0, imeY = 0, imeH = 20, imePendingPos = null;
  let imeMeasureCtx = null;
  function measureImePrefix(el) {
    const start = Math.min(el.selectionStart || 0, el.selectionEnd || 0);
    const val = el.value || '';
    const lineStart = val.lastIndexOf('\n', start - 1) + 1;
    const prefix = val.slice(lineStart, start);
    if (!prefix) return 0;
    try {
      const cs = hostWin.getComputedStyle?.(el);
      const f = cs
        ? (cs.font || `${cs.fontStyle || 'normal'} ${cs.fontWeight || '400'} ${cs.fontSize || '16px'} ${cs.fontFamily || 'sans-serif'}`)
        : '16px sans-serif';
      if (!imeMeasureCtx) imeMeasureCtx = doc.createElement('canvas')?.getContext?.('2d') || null;
      if (imeMeasureCtx && typeof imeMeasureCtx.measureText === 'function') {
        imeMeasureCtx.font = f;
        // Canvas measureText treats '\t' as a single space; expand to CSS tab-size: 8 stops.
        let expanded = prefix;
        if (prefix.includes('\t')) {
          expanded = '';
          for (const ch of prefix) expanded += ch === '\t' ? ' '.repeat(8 - (expanded.length % 8)) : ch;
        }
        return Math.round(imeMeasureCtx.measureText(expanded).width);
      }
    } catch {}
    return el.scrollLeft || 0;
  }
  // what the textarea held after the last edit of it (setIme's, or one the input event below has told the app of)
  let taHad = '';
  // The hidden password input beside a window's textarea (`ref`), the input method's field for a secret's field
  // (H.imeAction's 4): a secret's words are never put in a textarea, which the browser and assistive technology read
  // as plain text. Styled as the textarea is, out of sight and out of the Tab order.
  function makePasswordInput(d, ref) {
    const el = d.createElement('input');
    el.id = 'ime-pw';
    el.type = 'password';
    el.setAttribute('autocomplete', 'off');
    el.setAttribute('autocapitalize', 'off');
    el.setAttribute('autocorrect', 'off');
    el.setAttribute('spellcheck', 'false');
    el.tabIndex = -1;
    el.style.cssText = 'position:fixed;left:0;top:0;width:2px;height:20px;opacity:0;padding:0;border:0;overflow:hidden;' +
      'font-size:16px;caret-color:transparent;color:transparent;background:transparent;outline:none;pointer-events:none';
    if (ref && ref.parentNode) ref.parentNode.insertBefore(el, ref.nextSibling);
    else d.body.appendChild(el);
    return el;
  }
  // the input method's field for the field about to type (a secret's: the password input), and whether `el` is one of
  // the window's two
  const imeEl = () => (imeKind === 4 && pw ? pw : ta);
  const isImeEl = (el) => el != null && (el === ta || (pw != null && el === pw));
  H.setIme = (active, x, y, w, h, text, s, e) => {
    imeActive = active;
    const el = imeEl(), other = el === ta ? pw : ta;
    if (active && composing && doc.activeElement === el) {
      imePendingPos = [x, y, h];
    } else {
      imePendingPos = null;
      imeX = x;
      imeY = y;
      imeH = h;
      if (el === ta && el.style.width) el.style.width = '';
      el.style.left = `${x}px`;
      el.style.top = `${y}px`;
      el.style.height = `${h}px`;
    }
    // (the other one holds nothing and has no focus: a secret left in neither)
    if (other) {
      if (other.value) other.value = '';
      if (doc.activeElement === other) {
        imeRefocus = true;
        other.blur();
        imeRefocus = false;
      }
    }
    // the field's words and selection in the input method's own field, as the other hosts give theirs (the Mac's
    // NSTextInputClient, Android's InputConnection): an input method reads what is before the caret (WeChat's puts a
    // space between Chinese and Latin by it); left alone while it composes
    if (active && !composing) {
      const changed = el.value !== text || el.selectionStart !== s || el.selectionEnd !== e;
      if (el.value !== text) el.value = text;
      if (el.selectionStart !== s || el.selectionEnd !== e) el.setSelectionRange(s, e);
      // pre-scroll the hidden field to the caret so the first IME keystroke does not snap scrollTop/scrollLeft
      if (changed && typeof el.scrollWidth === 'number') {
        if (s === 0 && e === 0) {
          el.scrollTop = 0;
          el.scrollLeft = 0;
        } else if (s === text.length && e === text.length) {
          el.scrollTop = el.scrollHeight;
          el.scrollLeft = el.scrollWidth;
        }
      }
      taHad = text;
    }
    if (!active) {
      composing = false;
      compHasData = false;
      imePendingPos = null;
      if (ta && ta.style) ta.style.width = '';
      // (a secret is not kept once its field lets go)
      if (pw && pw.value) {
        pw.value = '';
        if (el === pw) taHad = '';
      }
      if (isImeEl(doc.activeElement)) doc.activeElement.blur();
    }
    if (active && doc.activeElement !== el) el.focus({ preventScroll: true });
  };

  // The input method's keyboard for the field about to type (@hostapi.ime_action, said before setIme: 0 none, 1 a
  // search's, 2 an address's, 3 a number's, 4 a secret's, 5 an email address's, 6 words taken as typed, 7 a number with a
  // fraction's), as the phones'
  // hosts ask theirs (ios_app.m's keyboardType, MBView's EditorInfo): the textarea's inputmode, its Enter key's word,
  // whether the keyboard corrects, spells or capitalises. A keyboard up for another field takes them only as it comes up
  // again, so the textarea focused is let go and focused again by setIme after (the tap that moved the field still
  // handled, frameInGesture: iOS keeps its keyboard up).
  const imeKinds = [
    {},
    { inputmode: 'search', enterkeyhint: 'search' },
    { inputmode: 'url', enterkeyhint: 'go', autocorrect: 'off' },
    { inputmode: 'numeric', enterkeyhint: 'done', autocorrect: 'off' },
    { autocorrect: 'off' },
    { inputmode: 'email', autocorrect: 'off' },
    { autocorrect: 'off' },
    { inputmode: 'decimal', enterkeyhint: 'done', autocorrect: 'off' },
  ];
  let imeKind = 0, imeRefocus = false;
  H.imeAction = (k) => {
    const kind = imeKinds[k] ? k : 0;
    if (kind === imeKind) return;
    const prevEl = imeEl();
    imeKind = kind;
    const nextEl = imeEl();
    const want = imeKinds[kind];
    for (const name of ['inputmode', 'enterkeyhint', 'autocorrect']) {
      if (want[name]) nextEl.setAttribute(name, want[name]);
      else nextEl.removeAttribute(name);
    }
    // (moving between the textarea and the password input: what the one let go held is not kept, a secret's least)
    if (prevEl !== nextEl) {
      composing = false;
      compHasData = false;
      imePendingPos = null;
      if (prevEl && prevEl.style) prevEl.style.width = '';
      prevEl.value = '';
      taHad = '';
    }
    if (doc.activeElement === prevEl) {
      composing = false;
      compHasData = false;
      imePendingPos = null;
      if (prevEl && prevEl.style) prevEl.style.width = '';
      imeRefocus = true;
      prevEl.blur();
      imeRefocus = false;
    }
  };

  // What an edit changed of the textarea's words `was`, to `now` with the caret at `caret`: [from, to, put], the words
  // of `was` from `from` to `to` replaced by `put`. What is after the caret is what it left alone, where `was` ends so
  // (an "a" put in before "aa" is put in there, though "aaa" could be read as it after them); the halves of a surrogate
  // pair stay together.
  function taEdit(was, now, caret) {
    const most = Math.min(was.length, now.length);
    let tail = now.length - caret;
    if (tail > was.length || !was.endsWith(now.slice(caret))) {
      tail = 0;
      while (tail < most && was[was.length - 1 - tail] === now[now.length - 1 - tail]) tail++;
    }
    let from = 0;
    while (from < most - tail && was[from] === now[from]) from++;
    if (from > 0 && (now.charCodeAt(from - 1) & 0xfc00) === 0xd800) from--;
    if (tail > 0 && (now.charCodeAt(now.length - tail) & 0xfc00) === 0xdc00) tail--;
    return [from, was.length - tail, now.slice(from, now.length - tail)];
  }

  function pos(e) {
    if (!rectValid) {
      const r = canvas.getBoundingClientRect();
      rectLeft = r.left;
      rectTop = r.top;
      rectValid = true;
    }
    return [e.clientX - rectLeft, e.clientY - rectTop];
  }

  // The window an event came in (the page's, or one opened beside it), as its view says, else its target's document's.
  function evWin(e) {
    if (e && e.view) return e.view;
    const doc = e && e.target && e.target.ownerDocument;
    return (doc && doc.defaultView) || null;
  }

  // An event's time `t`, on the clock of the window it came in (`src`: its performance.now's), on the page's own clock
  // (H.now's, a frame's tickSlot's): a window opened beside the page has a timeOrigin of its own, later than the page's,
  // and its events' times would read as before the page's frames by that much.
  function evClock(t, src) {
    if (!src || src === window || !src.performance) return t;
    const from = src.performance.timeOrigin;
    const to = performance.timeOrigin;
    if (!Number.isFinite(from) || !Number.isFinite(to)) return t;
    return t + (from - to);
  }

  // a pointer event, with its own time (on the page's performance.now clock, whichever window it came in: evClock)
  // while the app handles it; `src`, the window it came in (its coalesced samples' own, their event's)
  let evT = -1;
  function ptr(kind, e, button, fallbackTs, src) {
    // (ended by what was told just before, a press's own moves say: fingersTold)
    if (stopped) return;
    const [x, y] = pos(e);
    const t = e.timeStamp > 0 ? e.timeStamp : (fallbackTs !== undefined ? fallbackTs : e.timeStamp);
    evT = t > 0 ? evClock(t, src !== undefined ? src : evWin(e)) : t;
    if (FRAME_WORKER && kind >= 10 && winActive === 0) evT = fingersSaidAt = Math.max(evT, fingersSaidAt);
    toldAt = Math.max(toldAt, evT);
    try { cb.pointer(kind, x, y, button); } finally { evT = -1; }
  }

  const isIOS = () => {
    const nav = hostWin.navigator || navigator;
    const p = (nav.userAgentData && nav.userAgentData.platform) || nav.platform || '';
    const ua = nav.userAgent || '';
    return /iphone|ipad|ipod/i.test(p) || /iphone|ipad|ipod/i.test(ua) || (/mac/i.test(p) && nav.maxTouchPoints > 1);
  };

  let takePresses = null;
  // The input of a window (the page's, or one opened beside it: `win`, its id `wid`, its canvas and textarea in place
  // as it is set up): each event handled as that window's (inWin).
  function setupInput(win = window, wid = 0) {
    const on = (target, name, f, opts) => target.addEventListener(name, (e) => inWin(wid, () => f(e)), opts);
    const inputReady = () => !!cb && !stopped && activeBackendKind !== 'pending' && activeBackendKind !== 'none'
      && (known || !wantsWebGPU() || fallbackLocked);
    const onInput = (target, name, f, opts) => target.addEventListener(name, (e) => inWin(wid, () => {
      if (!inputReady()) return;
      f(e);
    }), opts);
    const onIme = onInput;
    const withSignal = (opts, signal) => {
      if (!signal) return opts;
      if (typeof opts === 'boolean') return { capture: opts, signal };
      return opts ? { ...opts, signal } : { signal };
    };
    // (a touch screen's fingers each by its pointerId, as they come: kinds 10 down, 11 moved, 12 up, 13 called off, what
    // they come to the app's to work out, ui's touches.pion)
    const touch = (e) => e.pointerType === 'touch';
    const modsOf = (e) => (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0);
    const tellModifiers = (mods, force = false) => {
      modsNow = mods;
      if (known && cb && (force || mods !== modifiersSaid)) cb.key(0, mods);
    };
    // The browser's own menu: shown where the app took nothing of the press or key that asks for it. The app answers as it
    // is handed that press or key (H.menuKept, @hostapi.menu_kept), and the answer is kept here for the `contextmenu`
    // that follows: at once after the press on macOS and Linux, after the button is let go on Windows, as the ContextMenu
    // key goes down or up. A primary press or a finger's asks for none: a menu coming of it (a finger held) is kept away.
    // `null`: nothing was asked of the app (a press elsewhere in the page).
    let menuAsk = null;
    // The pointer let go of for the browser's menu, whose own going up may still come: not told twice.
    let menuLetGo = null;
    on(win, 'pointerdown', () => { menuAsk = null; menuLetGo = null; }, true);
    // (hands the app what asks for a menu; true where the menu is the app's, as it is with an app that does not say)
    const askMenu = (tell, pid = null) => {
      H.menuKept = true;
      tell();
      menuAsk = { kept: H.menuKept, pid };
      return menuAsk.kept;
    };
    // (the canvas's, and what takes them in its place while a site is seen)
    const presses = (el, signal) => {
      // (Control with the primary button is macOS's secondary click, as mac_app.m takes it)
      const btnOf = (e) => (e.button === 2 || (e.button === 0 && e.ctrlKey && keysCmd() === 8 && !touch(e)) ? 2 : e.button === 1 ? 3 : 0);
      onInput(el, 'pointerdown', (e) => {
        e.preventDefault();
        // A key may have been held before the browser gained focus.
        tellModifiers(modsOf(e));
        // (a box over a site goes as the app says, the press going on: `under` stays; when the canvas takes the
        // press, it stays too and can capture it itself)
        const cap = el === canvas ? canvas : under || el;
        const pid = e.pointerId | 0;
        const btn = btnOf(e);
        activePointers.set(pid, { isTouch: touch(e), el: cap, btn, clientX: e.clientX, clientY: e.clientY });
        fingersTold();
        if (wid === 0) fingers.delete(e.pointerId);
        menuAsk = { kept: true, pid };
        if (cap && typeof cap.setPointerCapture === 'function') {
          try { cap.setPointerCapture(e.pointerId); } catch {}
        }
        if (touch(e)) { ptr(10, e, e.pointerId); if (isIOS()) frameInGesture(); }
        else if (btn === 2) askMenu(() => ptr(0, e, 2), pid);
        else if (e.button === 0 || e.button === 1) ptr(0, e, btn);
        // keep the keyboard on the input method's field while an editor has focus
        if (imeActive) imeEl().focus({ preventScroll: true });
      }, withSignal(undefined, signal));
      onInput(el, 'pointermove', (e) => {
        if (touch(e)) {
          // (told already, or with the next frame: fingersDue)
          if (wid === 0 && fingers.has(e.pointerId)) return;
          const list = typeof e.getCoalescedEvents === 'function' ? e.getCoalescedEvents() : null;
          if (list && list.length > 0) {
            // 14 records a move with more samples to come. Only the last (11) settles layout.
            for (let i = 0; i < list.length; i++) {
              ptr(i + 1 < list.length ? 14 : 11, list[i], e.pointerId, e.timeStamp, evWin(e));
            }
          } else {
            ptr(11, e, e.pointerId);
          }
        } else {
          ptr(1, e, 0);
        }
      }, withSignal(undefined, signal));
      if (FRAME_WORKER && wid === 0) {
        onInput(el, 'pointerrawupdate', (e) => {
          if (!frameWorker || !touch(e) || !activePointers.has(e.pointerId | 0)) return;
          if (!fingers.has(e.pointerId)) {
            fingers.set(e.pointerId, { down: activePointers.get(e.pointerId | 0), before: null, last: null, next: [], at: null,
              newest: -1, said: -1, past: false });
          }
          fingerSample(e);
        }, withSignal(undefined, signal));
      }
      onInput(el, 'pointerup', (e) => {
        const pid = e.pointerId | 0, was = activePointers.get(pid);
        activePointers.delete(pid);
        fingersTold();
        resumeDeferredIdlePrewarm(true);
        if (wid === 0) fingers.delete(e.pointerId);
        if (menuLetGo === pid) { menuLetGo = null; return; }
        if (touch(e)) { ptr(12, e, e.pointerId); if (isIOS()) frameInGesture(); }
        // (the button it went down as, Control let go before it or not)
        else if (e.button === 0) ptr(2, e, was && was.btn === 2 ? 2 : 0);
        else if (e.button === 1 || e.button === 2) ptr(2, e, btnOf(e));
      }, withSignal(undefined, signal));
      // On iOS WebKit, preventing pointerdown suppresses mouse compatibility events from down,
      // but an un-prevented touchend on the canvas still triggers synthetic tap activation/click
      // that blurs the textarea focused during pointerup's frameInGesture(), retracting the soft
      // keyboard. Suppress default touchend while an editor is active.
      onInput(el, 'touchend', (e) => {
        if (imeActive && e.cancelable) e.preventDefault();
      }, withSignal({ passive: false }, signal));
      onInput(el, 'pointercancel', (e) => {
        activePointers.delete(e.pointerId | 0);
        fingersTold();
        resumeDeferredIdlePrewarm(true);
        if (wid === 0) fingers.delete(e.pointerId);
        return touch(e) ? ptr(13, e, e.pointerId) : ptr(3, e, 0);
      }, withSignal(undefined, signal));
      // A move or a capture transfer between the app's own input layers is not leaving the window. Leaving them for
      // a site or the outside is: nothing of the app is hovered there.
      onInput(el, 'pointerleave', (e) => {
        const to = e.relatedTarget;
        const appInput = to === canvas || (to != null && (to === under || coverBoxes.includes(to)));
        if (e.pointerType === 'mouse' && !appInput) cb.pointer(7, -1, -1, 0);
      }, withSignal(undefined, signal));
      on(el, 'auxclick', (e) => { if (e.button === 1) e.preventDefault(); }, withSignal(undefined, signal));
      onInput(el, 'wheel', (e) => {
        const k = e.deltaMode === 1 ? 16 : e.deltaMode === 2 ? cssH : 1;
        const [x, y] = pos(e);
        // lines (a mouse wheel's notches, as Firefox says them): eased in by the app (phase 4)
        // what is held with it, above the phase (ui's wheel_mod_*: a trackpad's pinch comes as ctrl and the wheel, and
        // ctrl with a mouse's wheel is the browser's zoom too: both a pinch, no list scrolls by it)
        const mods = (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 | 16 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0);
        if (prewarmPlan) prewarmPlan.wheelUntil = performance.now() + PREWARM_DELAY_MS;
        glyphAheadWheelUntil = performance.now() + GLYPH_AHEAD_WHEEL_MS;
        H.wheelKept = true;
        cb.wheel(x, y, e.deltaX * k, e.deltaY * k, (e.deltaMode === 1 ? 4 : 0) | (mods << 4));
        // a pinch the app zoomed nothing by (@hostapi.wheel_kept: a picture, a remote screen) zooms the page
        if (!e.ctrlKey || H.wheelKept) e.preventDefault();
      }, withSignal({ passive: false }, signal));
    };
    takePresses = presses;
    const keymap = { Backspace: 1, Delete: 2, ArrowLeft: 3, ArrowRight: 4, ArrowUp: 5, ArrowDown: 6, Enter: 7, Home: 8, End: 9, PageUp: 15, PageDown: 16, Escape: 17, Tab: 18, ContextMenu: 54 };
    // Insert and the function keys are a key catcher's alone (a remote screen, a terminal: ui's named_key), so the
    // browser's own F5, F3, F6, F7 work everywhere else.
    const catchKeymap = { Insert: 41, F1: 42, F2: 43, F3: 44, F4: 45, F5: 46, F6: 47, F7: 48, F8: 49, F9: 50, F10: 51, F11: 52, F12: 53, ContextMenu: 54 };
    // (the key a physical key is on a US keyboard: a shortcut with Alt or Ctrl on a layout whose key gives no Latin
    // letter, or none at all, as macOS's Option does)
    const codeChar = (code) => {
      if (/^Key[A-Z]$/.test(code)) return code.slice(3).toLowerCase();
      if (/^Digit[0-9]$/.test(code)) return code.slice(5);
      return ({ Space: ' ', Minus: '-', Equal: '=', BracketLeft: '[', BracketRight: ']', Backslash: '\\', Semicolon: ';', Quote: "'", Comma: ',', Period: '.', Slash: '/', Backquote: '`' })[code] || '';
    };
    // the browser's own shortcuts left to it (reload, close, a new tab or window, the address bar, quit, zoom)
    const browsers = new Set(['r', 'w', 't', 'n', 'l', 'q', 'v']);
    // Modifier-only keys are input too. Other keys keep their normal path, including browser shortcuts.
    const modifiers = new Set(['Shift', 'Control', 'Alt', 'Meta', 'OS']);
    const nonModExcludedKeys = new Set(['Shift', 'Control', 'Alt', 'Meta', 'OS', 'AltGraph', 'CapsLock', 'NumLock', 'ScrollLock', 'Fn', 'FnLock']);
    const nonModExcludedCodes = new Set(['ShiftLeft', 'ShiftRight', 'ControlLeft', 'ControlRight', 'AltLeft', 'AltRight', 'MetaLeft', 'MetaRight', 'OSLeft', 'OSRight', 'CapsLock', 'NumLock', 'ScrollLock', 'Fn']);
    const physNonModKeys = new Map();
    nonModKeysByWin.set(wid, physNonModKeys);
    const heldKeys = new Map();
    const modifierKey = (e) => { if (modifiers.has(e.key)) tellModifiers(modsOf(e), true); };
    onInput(win, 'keydown', (e) => {
      if ((e.key === 'Meta' || e.key === 'OS') && keysCmd() === 8) {
        // On macOS browsers, pressing Meta suppresses keyup even for keys pressed before Meta went down.
        for (const entry of physNonModKeys.values()) entry.meta = true;
        for (const entry of heldKeys.values()) entry.meta = true;
      } else if (!nonModExcludedKeys.has(e.key) && !nonModExcludedCodes.has(e.code)) {
        const pk = e.code || e.key;
        if (pk) {
          physNonModKeys.set(pk, { meta: !!e.metaKey });
          nonModKeyDownSeq = (nonModKeyDownSeq + 1) & 0x7fffffff;
        }
      }
      modifierKey(e);
    }, true);
    onInput(win, 'keyup', modifierKey, true);
    const tellSpace = (held) => outside?.(OUTSIDE_SPACE, 0, held ? 1 : 0);
    // Physical key (e.code || e.key) -> { code, meta } dispatched to cb.key on keydown.
    // Paired so keyup never leaks IME composition, DOM inputs, or browser shortcuts, and always matches keydown's code.
    // On macOS browsers, holding Meta suppresses non-modifier keyup events; releasing Meta flushes those entries.
    const emitKey = (e, code, mods) => {
      if (code && e) heldKeys.set(e.code || e.key, { code, meta: !!e.metaKey });
      cb.key(code, mods);
    };
    // The ContextMenu key and Shift+F10: the browser's to go on with where the app took nothing of it. (Its keyup, by
    // which Windows' Chromium asks for the menu, as the keydown was.)
    let menuKeyKept = true, menuKeyAsk = null;
    const emitMenuKey = (e, code, mods) => {
      menuKeyKept = askMenu(() => emitKey(e, code, mods));
      menuKeyAsk = menuAsk;
      if (menuKeyKept) e.preventDefault();
    };
    // (a field of the page's own, none of the app's: the browser's menu always its)
    const inMirror = (t) => !!t?.closest?.('#a11y');
    const pageField = (t) => !isImeEl(t) && !inMirror(t) &&
      (!!t?.isContentEditable || ['INPUT', 'TEXTAREA', 'SELECT'].includes(t?.tagName));
    // Synthetic non-hardware key tap (soft keyboard Enter via input '\n', clipboard/context-menu Paste):
    // emit keydown immediately paired with OUTSIDE_KEY_UP so key_catcher_node never leaves a key stuck held.
    const tapKey = (code, mods) => {
      cb.key(code, mods);
      outside?.(OUTSIDE_KEY_UP, code, mods);
    };
    const resetKeys = () => {
      physNonModKeys.clear();
      tellSpace(false);
      if (heldKeys.size) {
        const pending = [...heldKeys.values()];
        heldKeys.clear();
        for (const entry of pending) outside?.(OUTSIDE_KEY_UP, entry.code, 0);
      }
      tellModifiers(0, true);
    };
    onInput(win, 'keyup', (e) => {
      if (e.key === 'Meta' || e.key === 'OS') {
        if (keysCmd() === 8) {
          for (const [pk, pentry] of physNonModKeys) {
            if (pentry.meta) physNonModKeys.delete(pk);
          }
        }
      } else {
        const pk = e.code || e.key;
        if (pk) physNonModKeys.delete(pk);
      }
      if (e.code === 'Space') tellSpace(false);
      if (e.isComposing || e.keyCode === 229) return;
      if (e.key === 'Meta' || e.key === 'OS') {
        if (keysCmd() === 8) {
          const mods = modsOf(e);
          const flushed = [];
          for (const [k, entry] of heldKeys) {
            if (entry.meta) {
              heldKeys.delete(k);
              flushed.push(entry.code);
            }
          }
          for (const code of flushed) outside?.(OUTSIDE_KEY_UP, code, mods);
        }
        return;
      }
      const k = e.code || e.key;
      if (e.key === 'ContextMenu' && menuKeyKept && !pageField(e.target)) e.preventDefault();
      // (the key's `contextmenu` comes with its keydown or this, or never, as macOS' Shift+F10: the answer to it is no
      // later one's)
      if (menuKeyAsk && (e.key === 'ContextMenu' || e.key === 'F10')) {
        const ask = menuKeyAsk;
        menuKeyAsk = null;
        win.setTimeout(() => inWin(wid, () => { if (menuAsk === ask) menuAsk = null; }), 100);
      }
      const entry = heldKeys.get(k);
      if (entry) {
        heldKeys.delete(k);
        outside?.(OUTSIDE_KEY_UP, entry.code, modsOf(e));
      }
    }, true);
    // Every `contextmenu` of the page comes here (its target the canvas, the input method's field, or, by the keyboard,
    // what has the browser's focus: often the body): kept away or left to the browser as menuAsk says.
    on(win, 'contextmenu', (e) => {
      if (e.defaultPrevented || pageField(e.target)) return;
      const ask = menuAsk;
      menuAsk = null;
      // While any pointer of the app's is held but the one that asks (a drag as the menu key goes down, a finger beside
      // the mouse, another button beside the one dragging, again and again): kept away whatever the app said, or the
      // menu would take that pointer's going up.
      const others = activePointers.size > (ask && activePointers.has(ask.pid) ? 1 : 0);
      // (one a screen reader asks of the widgets read out to it is asked of no app: kept away)
      if (others || (ask ? ask.kept : inMirror(e.target))) { e.preventDefault(); return; }
      if (!ask) return;
      // The browser's menu takes the pointer and the keyboard while it is up, and what is let go meanwhile is told no
      // page: let go of now.
      const held = ask.pid === null ? undefined : activePointers.get(ask.pid);
      if (held) {
        activePointers.delete(ask.pid);
        resumeDeferredIdlePrewarm(true);
        menuLetGo = ask.pid;
        try { held.el.releasePointerCapture(ask.pid); } catch {}
        ptr(3, e, 0);
      }
      resetKeys();
    });
    // (an answer no menu came of goes with the focus. A pointer called off keeps its own: a held finger's menu may
    // come after its pointercancel.)
    on(win, 'blur', () => { menuAsk = null; resetKeys(); });
    // Files dragged in from outside (the system's file manager) over this window and let go on it, said on `invar.drop`
    // as the desktop hosts say them (packages/ui/src/drop.pion): {"type":"over","x","y","wid"} as they move (where, as
    // a pointer's is: pos), {"type":"left","wid"} as they leave it (dragenter / dragleave come for each element they
    // cross: counted, the last leave the one that says so; the window losing focus or a drop ends it too), and once
    // let go {"type":"drop","x","y","pick","paths":[],"wid"}, their pick made in the drop's own event (H.dropFiles),
    // read as the app takes them; let go with no file in them (folders only), {"type":"left"}. Only a drag carrying
    // files is taken (its default, the browser opening the file, kept from it); words dragged in are the browser's.
    let dragDepth = 0, dragIn = false, dragX = NaN, dragY = NaN, dragOver = null;
    const dragFiles = (e) => {
      const ts = e.dataTransfer && e.dataTransfer.types;
      if (!ts) return false;
      if (typeof ts.contains === 'function' && !Array.isArray(ts)) return ts.contains('Files');
      return Array.from(ts).includes('Files');
    };
    const dropSay = (o) => { o.wid = wid; H.post('invar.drop', JSON.stringify(o), null); };
    const dragAt = (e) => {
      dragIn = true;
      const [x, y] = pos(e);
      if (x === dragX && y === dragY) return;
      dragX = x;
      dragY = y;
      const json = JSON.stringify({ type: 'over', x, y, wid });
      // (moves said before the app took the last one: only the latest kept)
      if (dragOver && posted.length > 0 && posted[posted.length - 1] === dragOver) {
        dragOver[1] = json;
        dragOver[3] = postUtf8Len('invar.drop') + postUtf8Len(json);
        return;
      }
      const n = posted.length;
      H.post('invar.drop', json, null);
      dragOver = posted.length === n + 1 ? posted[n] : null;
    };
    const dragEnd = (say) => {
      const was = dragIn;
      dragDepth = 0;
      dragIn = false;
      dragX = NaN;
      dragY = NaN;
      dragOver = null;
      if (was && say) dropSay({ type: 'left' });
    };
    on(win, 'dragenter', (e) => {
      if (!dragFiles(e)) return;
      e.preventDefault();
      dragDepth++;
      dragAt(e);
    });
    on(win, 'dragover', (e) => {
      if (!dragFiles(e)) return;
      e.preventDefault();
      if (e.dataTransfer) { try { e.dataTransfer.dropEffect = 'copy'; } catch (err) { /* read-only here */ } }
      dragAt(e);
    });
    on(win, 'dragleave', (e) => {
      if (!dragIn) return;
      dragDepth = Math.max(0, dragDepth - 1);
      if (dragDepth === 0) dragEnd(true);
    });
    on(win, 'drop', (e) => {
      if (!dragFiles(e)) { dragEnd(true); return; }
      e.preventDefault();
      dragEnd(false);
      const [x, y] = pos(e);
      const id = H.dropFiles(e.dataTransfer);
      if (id > 0) dropSay({ type: 'drop', x, y, pick: id, paths: [] });
      else dropSay({ type: 'left' });
    });
    on(win, 'blur', () => dragEnd(true));
    on(win, 'pagehide', () => { physNonModKeys.clear(); nonModKeysByWin.delete(wid); });
    on(doc, 'visibilitychange', () => { if (doc.hidden) resetKeys(); });
    const command = (e) => keysCmd() === 8 ? e.metaKey : e.ctrlKey;
    const browserKey = (e, c) => command(e) && ((browsers.has(c) && !(c === 'l' && e.shiftKey)) ||
      (!e.altKey && !(e.ctrlKey && e.metaKey) && ['+', '=', '-', '0'].includes(c)));
    // Cocoa translates these Control keys to editing commands in a field (mac_app.m's doCommandBySelector).
    // The browser's hidden IME field cannot move the app's caret itself, so send the same commands to the editor.
    const macEdit = (e) => {
      if (keysCmd() !== 8 || !e.ctrlKey || e.metaKey) return 0;
      const c = /^[a-z]$/i.test(e.key) ? e.key.toLowerCase() : /^Key[A-Z]$/.test(e.code) ? e.code.slice(3).toLowerCase() : e.key;
      if (e.altKey) return ({ b: 20, f: 21 })[c] || 0;
      if (e.shiftKey && !['a', 'b', 'e', 'f', 'n', 'p', 'v', 'ArrowLeft', 'ArrowRight'].includes(c)) return 0;
      return ({ a: 24, b: 3, d: 2, e: 25, f: 4, h: 1, k: 35, n: 6, p: 5, v: 16,
        ArrowLeft: 22, ArrowRight: 23, ArrowUp: 15, ArrowDown: 16 })[c] || 0;
    };
    // (the window's input method fields: its textarea, and its password input for a secret's field)
    const imeEls = [ta, pw].filter(Boolean);
    for (const field of imeEls) {
      onIme(field, 'keydown', (e) => {
      if (e.isComposing || e.keyCode === 229) return;
      const mods = modsOf(e);
      // a key catcher's focus (device, below): Insert and F1-F12 its own, and Alt too makes a shortcut; select all,
      // copy, cut are its keys
      if (catching && catchKeymap[e.key]) {
        const code = catchKeymap[e.key];
        if (code === 54 || (code === 51 && mods === 1)) { emitMenuKey(e, code, mods); return; }
        emitKey(e, code, mods);
        e.preventDefault();
        return;
      }
      if (catching && (e.metaKey || e.ctrlKey || e.altKey) && !keymap[e.key]) {
        // (AltGr, on Windows' and Linux's browsers, types a character through input: left to it)
        if (e.getModifierState?.('AltGraph') && !e.metaKey) return;
        const ascii = e.key.length === 1 && e.key.charCodeAt(0) >= 32 && e.key.charCodeAt(0) < 127;
        const c = ascii ? e.key.toLowerCase() : codeChar(e.code);
        if (c && !browserKey(e, c)) { emitKey(e, 1000 + c.charCodeAt(0), mods); e.preventDefault(); }
        return;
      }
      // Cocoa's Control-O inserts a newline and leaves the caret before it (two text commands).
      if (!catching && keysCmd() === 8 && e.ctrlKey && !e.altKey && !e.metaKey && !e.shiftKey && e.key.toLowerCase() === 'o') {
        emitKey(e, 7, 1); cb.key(3, 0); e.preventDefault(); return;
      }
      const edit = !catching && macEdit(e);
      if (edit) { emitKey(e, edit, e.shiftKey ? 1 : 0); e.preventDefault(); return; }
      if ((e.metaKey || e.ctrlKey) && !keymap[e.key]) {
        const c = e.key.toLowerCase();
        const own = command(e) ? { a: 12, c: 13, x: 14 }[c] : undefined;
        if (own) { emitKey(e, own, mods); e.preventDefault(); }
        else if (c.length === 1 && !browserKey(e, c)) { emitKey(e, 1000 + c.charCodeAt(0), mods); e.preventDefault(); }
        return; // paste arrives as a paste event
      }
      if (!catching && e.key === 'F10' && mods === 1) {
        emitMenuKey(e, 51, mods);
        return;
      }
      const code = keymap[e.key];
      if (code === 54) { emitMenuKey(e, code, mods); return; }
      if (code) { emitKey(e, code, mods); e.preventDefault(); }
    });
    }
    // with no field focused, the keys are the app's (its shortcuts, Escape, the arrows; a character as 1000 + it)
    onInput(win, 'keydown', (e) => {
      const keptEsc = e === escKept;
      if (keptEsc) escKept = null;
      if ((e.defaultPrevented && !keptEsc) || isImeEl(e.target) || imeActive || e.isComposing || e.keyCode === 229) return;
      if (e.target?.isContentEditable || ['INPUT', 'TEXTAREA', 'SELECT'].includes(e.target?.tagName)) return;
      if (!catching && e.altKey && !e.shiftKey && !e.ctrlKey && !e.metaKey && e.key === 'ArrowLeft') {
        if (goBack(e)) return;
      }
      const mods = modsOf(e);
      if (!catching && e.key === 'F10' && mods === 1) {
        emitMenuKey(e, 51, mods);
        return;
      }
      const code = keymap[e.key];
      if (code === 54) { emitMenuKey(e, code, mods); return; }
      if (code) { emitKey(e, code, mods); e.preventDefault(); return; }
      const c = e.key.length === 1 ? e.key.toLowerCase() : '';
      if (!c) return;
      if (browserKey(e, c)) return;
      if (e.code === 'Space' && !e.repeat) tellSpace(true);
      // select all, copy (the words picked with the pointer), cut: the editor's codes
      const own = command(e) ? { a: 12, c: 13, x: 14 }[c] : undefined;
      emitKey(e, own ?? 1000 + c.charCodeAt(0), mods);
      e.preventDefault();
    });
    onInput(win, 'mouseup', (e) => { if (e.button === 3) goBack(e); });
    // What an input method did to its field goes to the app's as what it changed there, not as what it says it put in:
    // voice input writes a guess and replaces it as it hears more (iOS's dictation selects its last guess and inserts
    // the next over it; another's keyboard may delete it key by key and type the next), corrections and suggestions
    // replace a word, each an event whose data is only the new words. (The textarea is given the field's words again
    // as the app says them, setIme.)
    for (const field of imeEls) onIme(field, 'input', (e) => {
      if (e.isComposing || composing) return;
      const was = taHad, now = field.value;
      taHad = now;
      const [from, to, put] = taEdit(was, now, field.selectionStart);
      // (a line's end typed by a keyboard that does not send the key: as the key, ios_app.m's insertText)
      if (from === to && put === '\n') { tapKey(7, 0); return; }
      if (to > from) cb.text(3, '', from, to);
      if (to > from || put) cb.text(0, put, 0, 0);
    });
    // The keyboard put away by the person (Safari's Done over it), not by the app: the field lets go of the focus, as
    // the phones' apps' do (or setIme would take the focus back and the keyboard come up again). (The page sent behind
    // blurs the textarea too, and leaves it the focused element.)
    for (const field of imeEls) on(field, 'blur', () => {
      if (!imeRefocus && imeActive && keyboardOver() > 0 && !isImeEl(doc.activeElement)) {
        cb.text(7, '', 0, 0);
        H.requestFrame();
      }
    });
    // ⌘V (the browser's paste): files on the clipboard (copied in Finder, a screenshot's picture) are the app's ⌘V
    // (1000 + v), which reads the clipboard for them (H.clipRead: this paste's, as the page may not read files off the
    // clipboard itself), as the Mac's host's paste_now; else its words, put in as typed
    const pasted = (e) => {
      const files = [...(e.clipboardData?.files || [])];
      if (files.length) {
        pasteHeld = { files, text: e.clipboardData.getData('text/plain') || '' };
        tapKey(1000 + 'v'.charCodeAt(0), keysCmd());
      } else {
        const t = e.clipboardData?.getData('text/plain') || '';
        if (t && isImeEl(e.target)) cb.text(0, t, 0, 0);
        else if (t) return;
      }
      e.preventDefault();
    };
    for (const field of imeEls) onIme(field, 'paste', pasted);
    // (with no field focused, what is pasted goes to the page: a chat's ⌘V of a picture with the composer not focused)
    onInput(win, 'paste', (e) => { if (!isImeEl(e.target)) pasted(e); });
    for (const field of imeEls) {
      onIme(field, 'compositionstart', () => {
        composing = true;
        compHasData = false;
        imePendingPos = null;
        if (field === ta) {
          // Expand width during composition and shift left by the prefix width on the caret's line
          // so scrollLeft stays 0 as the preedit grows; otherwise a 2px textarea scrolls horizontally
          // on every keystroke and pulls the browser's marked-text anchor rect left.
          const px = measureImePrefix(field);
          const w = Math.max(field.scrollWidth || 0, px) + 1024;
          field.style.left = `${imeX - px}px`;
          field.style.width = `${w}px`;
          field.scrollLeft = 0;
        }
      });
      onIme(field, 'compositionupdate', (e) => {
        const data = e.data || '';
        if (data) compHasData = true;
        cb.text(1, data, data.length, 0);
      });
    }
    for (const field of imeEls) onIme(field, 'compositionend', (e) => {
      const hadData = compHasData;
      composing = false;
      compHasData = false;
      const pending = imePendingPos;
      imePendingPos = null;
      if (field === ta) field.style.width = '';
      // Flush deferred position on commit (or empty-preedit end) so back-to-back compositions
      // starting before the next rAF (e.g. Hangul) anchor at the new caret; on cancel of a
      // non-empty preedit, restore the pre-composition anchor instead of jumping to preedit end.
      if (pending && (e.data || !hadData)) {
        const [px, py, ph] = pending;
        imeX = px;
        imeY = py;
        imeH = ph;
        field.style.left = `${px}px`;
        field.style.top = `${py}px`;
        field.style.height = `${ph}px`;
      } else if (field === ta) {
        field.style.left = `${imeX}px`;
      }
      taHad = field.value;
      cb.text(1, '', 0, 0);
      if (e.data) cb.text(0, e.data, 0, 0);
    });
    const sizeChanged = () => inWin(wid, () => { sizeDirty = true; rectValid = false; H.requestFrame(); });
    on(win, 'resize', sizeChanged);
    on(win, 'scroll', () => { rectValid = false; });
    // (the soft keyboard coming or going changes no size of the page's: keyboardOver)
    if (win.visualViewport) {
      on(win.visualViewport, 'resize', () => { rectValid = false; H.requestFrame(); });
      on(win.visualViewport, 'scroll', () => { rectValid = false; H.requestFrame(); });
    }
    const Observer = win.ResizeObserver || (typeof ResizeObserver !== 'undefined' ? ResizeObserver : undefined);
    const bindCanvas = (el) => {
      if (canvasAbort) { try { canvasAbort.abort(); } catch {} }
      canvasAbort = typeof AbortController === 'function' ? new AbortController() : null;
      const sig = canvasAbort ? canvasAbort.signal : undefined;
      if (sizeObserver) { try { sizeObserver.disconnect(); } catch {} sizeObserver = null; }
      presses(el, sig);
      if (wid === 0) {
        const drawn = surfaces.get(el) || el;
        drawn.addEventListener('webglcontextlost', contextLost, withSignal(undefined, sig));
        drawn.addEventListener('webglcontextrestored', () => inWin(0, contextRestored), withSignal(undefined, sig));
      } else {
        el.addEventListener('webglcontextlost', (e) => {
          e.preventDefault();
          inWin(wid, resetPendingState);
        }, withSignal(undefined, sig));
        el.addEventListener('webglcontextrestored', () => inWin(wid, () => {
          setupGL();
          glassLost();
          uploadedFor = -1;
          if (wins[wid] && wins[wid].texs) wins[wid].texs.clear();
          slotAtlas();
          H.requestFrame();
        }), withSignal(undefined, sig));
      }
      if (Observer) {
        sizeObserver = new Observer(sizeChanged);
        sizeObserver.observe(el);
      }
    };
    rebindCanvasEl = bindCanvas;
    bindCanvas(canvas);
    // A window can move between displays with different scales without changing its CSS size (and so without a
    // resize event). Watch the current resolution, then subscribe to the new one when it changes.
    if (win.matchMedia) {
      let resolution;
      const watch = () => {
        if (resolution) resolution.removeEventListener('change', changed);
        resolution = win.matchMedia(`(resolution: ${win.devicePixelRatio || 1}dppx)`);
        resolution.addEventListener('change', changed);
      };
      const changed = () => {
        watch();
        H.requestFrame();
      };
      watch();
    }
  }

  // the pointer's shape (@hostapi.set_cursor)
  const cursors = ['default', 'pointer', 'text', 'ew-resize', 'ns-resize', 'grab', 'grabbing', 'crosshair', 'not-allowed', 'nwse-resize', 'nesw-resize'];
  // (the page's, which all that takes presses inherits)
  H.setCursor = (k) => { doc.body.style.cursor = cursors[k] || 'default'; };
  // the system's own hover tip (@hostapi.system_tip, HTML's own `title`): the canvas's `title`, the browser's tip over
  // it at the browser's delay, in its place and look; "" none, the attribute taken away. The box is the browser's: the
  // whole canvas (its words changed as the pointer moves onto another node that says others)
  H.setSystemTip = (t) => {
    const cv = canvas || doc.querySelector('canvas');
    if (!cv) return;
    if (t) { if (cv.getAttribute('title') !== t) cv.setAttribute('title', t); }
    else if (cv.hasAttribute('title')) cv.removeAttribute('title');
  };
  H.clipboardSet = (s) => H.clipboardSetThen(s);
  // the same, answering whether the browser took them (@hostapi.clipboard_set_then): false with no Clipboard API (not a
  // secure context) or where the write is refused (the page not focused, no leave to write)
  H.clipboardSetThen = (s) => {
    try {
      const w = navigator.clipboard?.writeText(s);
      return w ? w.then(() => true, () => false) : Promise.resolve(false);
    } catch (e) {
      return Promise.resolve(false);
    }
  };
  // words and HTML on the clipboard in one atomic write (@hostapi.clipboard_set_html_then): false when both are empty,
  // no Clipboard API, write refused, or HTML-only without ClipboardItem support
  H.clipboardSetHtmlThen = (text, html) => {
    const hasText = typeof text === 'string' && text.length > 0;
    const hasHtml = typeof html === 'string' && html.length > 0;
    if (!hasText && !hasHtml) return Promise.resolve(false);
    const cl = navigator.clipboard;
    if (!cl) return Promise.resolve(false);
    try {
      if (hasHtml && cl.write && typeof ClipboardItem !== 'undefined') {
        const items = { 'text/html': new Blob([html], { type: 'text/html' }) };
        if (hasText) items['text/plain'] = new Blob([text], { type: 'text/plain' });
        return cl.write([new ClipboardItem(items)]).then(() => true, () => false);
      }
      if (hasText && cl.writeText) {
        return cl.writeText(text).then(() => true, () => false);
      }
      return Promise.resolve(false);
    } catch (e) {
      return Promise.resolve(false);
    }
  };
  // a picture on the clipboard (@hostapi.clipboard_set_image_then): a PNG's bytes as they are, any other picture the
  // browser decodes drawn once and written as PNG (the only picture type every browser's clipboard takes); false with
  // no bytes, no Clipboard API or ClipboardItem, a picture it cannot decode, or the write refused. The write begins at
  // once (within the press), the PNG of another picture handed to it as a promise.
  function safeNavigatorClipboard() {
    try { return typeof navigator !== 'undefined' ? navigator.clipboard : null; } catch { return null; }
  }
  function safeClipboardItemCtor() {
    try { return typeof ClipboardItem !== 'undefined' ? ClipboardItem : null; } catch { return null; }
  }
  function bytesToPngBlob(bytes) {
    if (!bytes || !bytes.length) return null;
    const isPng = bytes.length >= 8 && bytes[0] === 0x89 && bytes[1] === 0x50 && bytes[2] === 0x4e &&
      bytes[3] === 0x47 && bytes[4] === 0x0d && bytes[5] === 0x0a && bytes[6] === 0x1a && bytes[7] === 0x0a;
    if (isPng) return new Blob([bytes], { type: 'image/png' });
    if (typeof createImageBitmap !== 'function') return null;
    return createImageBitmap(new Blob([bytes])).then((bmp) => {
      try {
        const w = bmp.width, h = bmp.height;
        if (!(w > 0 && h > 0)) throw new Error('empty picture');
        if (typeof OffscreenCanvas !== 'undefined') {
          const c = new OffscreenCanvas(w, h);
          const ctx = c.getContext('2d');
          if (!ctx) throw new Error('no 2d context');
          ctx.drawImage(bmp, 0, 0);
          return c.convertToBlob({ type: 'image/png' });
        }
        const c = document.createElement('canvas');
        c.width = w;
        c.height = h;
        const ctx = c.getContext('2d');
        if (!ctx) throw new Error('no 2d context');
        ctx.drawImage(bmp, 0, 0);
        return new Promise((res, rej) => c.toBlob((b) => (b ? res(b) : rej(new Error('no PNG'))), 'image/png'));
      } finally {
        bmp.close?.();
      }
    });
  }
  H.clipboardImageThen = (bytes) => {
    const cl = safeNavigatorClipboard();
    const Item = safeClipboardItemCtor();
    if (!bytes || !bytes.length || !cl || !cl.write || !Item) return Promise.resolve(false);
    try {
      const png = bytesToPngBlob(bytes);
      if (!png) return Promise.resolve(false);
      return cl.write([new Item({ 'image/png': png })]).then(() => true, () => false);
    } catch (e) {
      return Promise.resolve(false);
    }
  };
  let nextClipImageReq = 0;
  const pendingClipImages = new Map();
  function clearPendingClipImages() {
    if (!pendingClipImages.size) return;
    const entries = Array.from(pendingClipImages.values());
    pendingClipImages.clear();
    for (const entry of entries) {
      entry.cancelled = true;
      entry.onDone = null;
      if (!entry.blobSettled) {
        entry.blobSettled = true;
        entry.rejectBlob(new Error('stopped'));
      }
    }
  }
  H.clipboardImageBegin = (onDone) => {
    if (stopped) return 0;
    const cl = safeNavigatorClipboard();
    const Item = safeClipboardItemCtor();
    if (!cl || !cl.write || !Item) return 0;
    let resolveBlob, rejectBlob;
    const blobPromise = new Promise((res, rej) => { resolveBlob = res; rejectBlob = rej; });
    blobPromise.catch(() => {});
    const reqId = (nextClipImageReq = nextClipImageReq >= 0x3fffffff ? 1 : nextClipImageReq + 1);
    const entry = {
      resolveBlob,
      rejectBlob,
      finishCalled: false,
      blobSettled: false,
      cancelled: false,
      doneFired: false,
      onDone: typeof onDone === 'function' ? onDone : null,
    };
    const fireDone = (ok) => {
      if (entry.doneFired || entry.cancelled || stopped) return;
      entry.doneFired = true;
      pendingClipImages.delete(reqId);
      if (!entry.blobSettled) {
        entry.blobSettled = true;
        entry.rejectBlob(new Error(ok ? 'write settled early' : 'write rejected'));
      }
      const cb = entry.onDone;
      entry.onDone = null;
      if (cb) cb(ok === true);
    };
    let writePromise;
    try {
      writePromise = cl.write([new Item({ 'image/png': blobPromise })]);
    } catch (e) {
      entry.cancelled = true;
      entry.blobSettled = true;
      entry.onDone = null;
      rejectBlob(e);
      return 0;
    }
    pendingClipImages.set(reqId, entry);
    Promise.resolve(writePromise).then(
      () => fireDone(true),
      () => fireDone(false),
    );
    return reqId;
  };
  H.clipboardImageFinish = (reqId, bytes) => {
    const entry = pendingClipImages.get(reqId);
    if (!entry || entry.cancelled || entry.finishCalled || entry.blobSettled || stopped) return;
    entry.finishCalled = true;
    try {
      const png = bytesToPngBlob(bytes);
      if (!png) {
        entry.blobSettled = true;
        entry.rejectBlob(new Error('empty or invalid image'));
        return;
      }
      if (typeof png.then === 'function') {
        png.then(
          (blob) => {
            if (entry.cancelled || stopped || entry.blobSettled) return;
            entry.blobSettled = true;
            entry.resolveBlob(blob);
          },
          (err) => {
            if (entry.cancelled || stopped || entry.blobSettled) return;
            entry.blobSettled = true;
            entry.rejectBlob(err);
          },
        );
        return;
      }
      entry.blobSettled = true;
      entry.resolveBlob(png);
    } catch (e) {
      if (!entry.blobSettled) {
        entry.blobSettled = true;
        entry.rejectBlob(e);
      }
    }
  };
  H.clipboardImageCancel = (reqId) => {
    const entry = pendingClipImages.get(reqId);
    if (!entry) return;
    pendingClipImages.delete(reqId);
    entry.cancelled = true;
    entry.onDone = null;
    if (!entry.blobSettled) {
      entry.blobSettled = true;
      entry.rejectBlob(new Error('cancelled'));
    }
  };
  // The floating text menu over words picked by a finger (@hostapi.text_menu: a field's, or the page's words a finger
  // held, as Android's ActionMode and iOS's edit menu): a small bar of the page's own over the rectangle given (under
  // it where there is no room over it), offering what `can` says (1 cut, 2 copy, 4 paste, 8 select all), each done as
  // the native hosts' menus do (the field's keys 14, 13, 12 and ⌘V / Ctrl+V for paste, so async clipboard reads stay
  // bound to the field/document version that initiated them), in the browser's language; put away when not shown, and
  // as one of it is pressed.
  let menuEl = null;
  // the words of the app's own items, a line each in their order (@hostapi.text_menu_own), offered where `can` says 64,
  // after the others; the k-th chosen, the key 60 + k (8 at most)
  let menuOwn = [];
  H.textMenuOwn = (s) => { menuOwn = s ? s.split('\n').slice(0, 8) : []; };
  H.textMenu = (shown, x, y, w, h, can) => {
    if (!shown) {
      if (menuEl) { menuEl.remove(); menuEl = null; }
      return;
    }
    if (!menuEl) {
      menuEl = document.createElement('div');
      menuEl.style.cssText = 'position:fixed;z-index:10;display:flex;gap:2px;padding:4px;border-radius:999px;' +
        'background:#2c2c2e;box-shadow:0 4px 16px rgba(0,0,0,.25);font:500 14px system-ui,sans-serif;' +
        'transform:translate(-50%,0);touch-action:none;user-select:none;-webkit-user-select:none';
      for (const ev of ['pointerdown', 'pointerup', 'touchstart', 'touchend', 'mousedown', 'mouseup']) {
        menuEl.addEventListener(ev, (e) => e.stopPropagation());
      }
      document.body.append(menuEl);
    }
    const zh = (navigator.language || '').toLowerCase().startsWith('zh');
    const items = [
      [1, zh ? '剪切' : 'Cut', () => cb.key(14, 0)],
      [2, zh ? '复制' : 'Copy', () => cb.key(13, 0)],
      [4, zh ? '粘贴' : 'Paste', () => tapKey(1000 + 'v'.charCodeAt(0), keysCmd())],
      [8, zh ? '全选' : 'Select all', () => cb.key(12, 0)],
      ...menuOwn.map((label, k) => [64, label, () => cb.key(60 + k, 0)]),
    ];
    menuEl.replaceChildren();
    for (const [bit, label, act] of items) {
      if (!(can & bit) || !label) continue;
      const b = document.createElement('button');
      b.textContent = label;
      b.style.cssText = 'border:0;background:none;color:#fff;font:inherit;padding:6px 12px;border-radius:999px;cursor:pointer';
      b.addEventListener('click', (e) => {
        e.stopPropagation();
        if (menuEl) { menuEl.remove(); menuEl = null; }
        act();
        H.requestFrame();
      });
      menuEl.append(b);
    }
    const r = canvas.getBoundingClientRect();
    const above = y - 48;
    menuEl.style.left = (r.left + x + w / 2) + 'px';
    menuEl.style.top = (r.top + (above >= 8 ? above : y + h + 12)) + 'px';
  };
  // the word around a UTF-16 offset as the browser finds words (Intl.Segmenter: a dictionary's in Chinese), start × 2³²
  // + end; -1 without one
  const words = typeof Intl !== 'undefined' && Intl.Segmenter ? new Intl.Segmenter(undefined, { granularity: 'word' }) : null;
  H.wordAt = (t, o) => {
    if (!words) return -1;
    const seg = words.segment(t).containing(o);
    return seg ? seg.index * 4294967296 + seg.index + seg.segment.length : -1;
  };
  // a URL handed to the browser: a tab of its own (noopener: the page cannot reach this one; window.open then answers
  // null whether or not it opened, so it is taken as handed over). A mail or phone link (`mailto:`, `tel:`, any case)
  // is handed to its app from this page instead: the browser shows no page for it, and a tab of its own would stay
  // blank. Only those two, and only a string: any other scheme (`javascript:`, `data:`, one unknown) or value never
  // navigates this page.
  H.openUrl = (u) => {
    window.__opened = (window.__opened || []).concat([u]);
    if (typeof u === 'string' && /^(?:mailto|tel):/i.test(u)) {
      window.location.assign(u);
      return true;
    }
    window.open(u, '_blank', 'noopener');
    return true;
  };
  H.log = (s) => {
    console.log(s);
    const l = window.__logs;
    l.push(s);
    if (l.length > LOGS_MOST) l.splice(0, l.length - LOGS_MOST);
  };
  H.benchMode = () => Number(params.get('bench') || 0);
  // the app's end: no frame after it (a page cannot close itself; whoever drives it reads __done)
  H.exit = (code) => { window.__done = code; document.title = 'DONE ' + code; };
  H.eventTime = () => evT;
  // The page's media queries the host reads as each frame begins (the system's dark, reduced motion and transparency,
  // contrast; what pointing devices the machine has): each one's MediaQueryList made once, as its change is listened
  // Cache both MediaQueryList and its current boolean matches per query; invalidate via the list's
  // change event so hot pointer/build reads stay pure JS Map lookups without DOM getter overhead.
  const mediaLists = new Map();
  const mediaVals = new Map();
  const mediaUnsubs = [];
  // ---- Display P3 wide-gamut opt-in (default OFF = zero behavioral change) ----
  let colorGamutRequested = 0;
  let surfaceGamutP3 = 0;
  let glGamutApplied = false;
  let wgpuGamutApplied = false;

  function setGamutUniform(gf) {
    if (!progCur || !progCur.u || !progCur.u.u_gamut) return;
    if (progCur.gamutSent !== gf) {
      gl.uniform1f(progCur.u.u_gamut, gf);
      progCur.gamutSent = gf;
    }
  }
  function gamutFlagsFor(tid, im, texP3Override) {
    let gf = surfaceGamutP3 ? 1 : 0;
    if (tid > 0 && im) {
      let texP3;
      if (texP3Override !== undefined) texP3 = texP3Override ? 1 : 0;
      else if (tid <= LAYER_TEX) texP3 = im.gamutP3 ? 1 : 0;
      else if (im.gamutP3 !== undefined) texP3 = im.gamutP3 ? 1 : 0;
      else return gf;
      if (texP3 && !surfaceGamutP3) gf |= 2;
      else if (!texP3 && surfaceGamutP3) gf |= 4;
    }
    return gf;
  }
  function displaySupportsP3(winObj) {
    const w = winObj || (typeof window !== 'undefined' ? window : null);
    try {
      return !!(w && typeof w.matchMedia === 'function' && w.matchMedia('(color-gamut: p3)').matches);
    } catch {
      return false;
    }
  }
  function applyCurrentWinColorGamut() {
    const prevP3 = surfaceGamutP3;
    const winObj = hostWin || (typeof window !== 'undefined' ? window : null);
    const want = (colorGamutRequested === 1 && displaySupportsP3(winObj)) ? 1 : 0;
    if (isWgpuActive() && wgpuWin && wgpuWin.ctx && wgpuState && wgpuState.device && !wgpuState.lost) {
      if ((want ? !wgpuGamutApplied : wgpuGamutApplied) || surfaceGamutP3 !== want) {
        const cfg = (cs) => {
          const c = { device: wgpuState.device, format: wgpuState.surfFmt, alphaMode: 'premultiplied', usage: WGPU_TEX_RENDER };
          if (cs) c.colorSpace = cs;
          return c;
        };
        let ok = false;
        if (want) {
          try { wgpuWin.ctx.configure(cfg('display-p3')); ok = true; }
          catch { try { wgpuWin.ctx.configure(cfg()); } catch {} }
        } else {
          try { wgpuWin.ctx.configure(cfg()); } catch {}
        }
        wgpuGamutApplied = ok;
        surfaceGamutP3 = ok ? 1 : 0;
        if (surfaceGamutP3 !== prevP3) {
          slotsInvalidate();
          wgpuWin.blPyCache = null;
          wgpuWin.cvOk = false;
          wgpuWin.swapOk = false;
          wgpuWin.solidBundle = null;
          dirtyWhole = true;
          H.requestFrame();
        }
      }
      return;
    }
    if (gl && !(gl.isContextLost && gl.isContextLost())) {
      if ((want ? !glGamutApplied : glGamutApplied) || surfaceGamutP3 !== want) {
        let ok = false;
        if (want) {
          if ('drawingBufferColorSpace' in gl) {
            try { gl.drawingBufferColorSpace = 'display-p3'; ok = gl.drawingBufferColorSpace === 'display-p3'; } catch {}
          }
          if (ok && 'unpackColorSpace' in gl) {
            try { gl.unpackColorSpace = 'display-p3'; } catch {}
          }
        } else {
          if ('drawingBufferColorSpace' in gl) { try { gl.drawingBufferColorSpace = 'srgb'; } catch {} }
          if ('unpackColorSpace' in gl) { try { gl.unpackColorSpace = 'srgb'; } catch {} }
        }
        glGamutApplied = !!(want && ok);
        surfaceGamutP3 = glGamutApplied ? 1 : 0;
        if (surfaceGamutP3 !== prevP3) {
          if (winActive !== 0 && wins[winActive] && wins[winActive].texs) {
            for (const [kt, ke] of wins[winActive].texs) {
              if (kt > STREAM_TEX && kt <= VIEW_TEX && ke) ke.gen = -1;
            }
          }
          slotsInvalidate();
          blPyCache = null;
          cvOk = false;
          dirtyWhole = true;
          progGen++;
          H.requestFrame();
        }
      }
      return;
    }
    surfaceGamutP3 = 0;
  }
  function applyWebColorGamutAll() {
    if (!wins[0]) {
      applyCurrentWinColorGamut();
      return;
    }
    for (let i = 0; i < MB_WINS; i++) {
      const s = wins[i];
      if (!s || (i !== 0 && (s.closed || s.closing))) continue;
      inWin(i, applyCurrentWinColorGamut);
    }
  }
  let mainP3Unsub = null;
  function bindWinP3Watch(s) {
    if (!s || s.closed || s.closing || s.p3Unsub || colorGamutRequested !== 1) return;
    const win = s.win;
    if (!win || typeof win.matchMedia !== 'function') return;
    try {
      const pmq = win.matchMedia('(color-gamut: p3)');
      if (!pmq) return;
      const wid = s.wid;
      const onP3Change = () => {
        if (colorGamutRequested === 1 && !s.closed && !s.closing) inWin(wid, applyCurrentWinColorGamut);
      };
      if (typeof pmq.addEventListener === 'function') {
        pmq.addEventListener('change', onP3Change);
        s.p3Unsub = () => { try { pmq.removeEventListener('change', onP3Change); } catch {} };
      } else if (typeof pmq.addListener === 'function') {
        pmq.addListener(onP3Change);
        s.p3Unsub = () => { try { pmq.removeListener(onP3Change); } catch {} };
      }
    } catch {}
  }
  function unbindWinP3Watch(s) {
    if (!s || !s.p3Unsub) return;
    try { s.p3Unsub(); } catch {}
    s.p3Unsub = null;
  }
  function unbindAllP3Watches() {
    if (mainP3Unsub) {
      try { mainP3Unsub(); } catch {}
      mainP3Unsub = null;
    }
    for (let i = 1; i < MB_WINS; i++) {
      if (wins[i]) unbindWinP3Watch(wins[i]);
    }
  }
  function syncP3MediaWatches() {
    if (colorGamutRequested !== 1) {
      unbindAllP3Watches();
      return;
    }
    if (!mainP3Unsub && typeof window !== 'undefined' && typeof window.matchMedia === 'function') {
      try {
        const mq = window.matchMedia('(color-gamut: p3)');
        if (mq) {
          const onMainP3Change = () => {
            if (colorGamutRequested !== 1) return;
            applyWebColorGamutAll();
          };
          if (typeof mq.addEventListener === 'function') {
            mq.addEventListener('change', onMainP3Change);
            mainP3Unsub = () => { try { mq.removeEventListener('change', onMainP3Change); } catch {} };
          } else if (typeof mq.addListener === 'function') {
            mq.addListener(onMainP3Change);
            mainP3Unsub = () => { try { mq.removeListener(onMainP3Change); } catch {} };
          }
        }
      } catch {}
    }
    for (let i = 1; i < MB_WINS; i++) {
      const s = wins[i];
      if (s && !s.closed && !s.closing) bindWinP3Watch(s);
    }
  }
  H.setColorGamut = (code) => {
    const c = code | 0;
    if (c !== 0 && c !== 1) return false;
    colorGamutRequested = c;
    syncP3MediaWatches();
    applyWebColorGamutAll();
    return true;
  };
  H.surfaceGamut = () => surfaceGamutP3 ? 1 : 0;

  const mediaList = (q) => {
    if (typeof window === 'undefined' || !window.matchMedia) return null;
    let mq = mediaLists.get(q);
    if (!mq) {
      mq = matchMedia(q);
      mediaLists.set(q, mq);
      if (mq) {
        const onChange = (e) => {
          mediaVals.set(q, !!(e && 'matches' in e ? e.matches : mq.matches));
          H.requestFrame();
        };
        if (typeof mq.addEventListener === 'function') {
          mq.addEventListener('change', onChange);
          mediaVals.set(q, !!mq.matches);
          mediaUnsubs.push(() => { try { mq.removeEventListener('change', onChange); } catch {} });
        } else if (typeof mq.addListener === 'function') {
          mq.addListener(onChange);
          mediaVals.set(q, !!mq.matches);
          mediaUnsubs.push(() => { try { mq.removeListener(onChange); } catch {} });
        }
      }
    }
    return mq;
  };
  var clearMediaCaches = () => {
    for (const unsub of mediaUnsubs) unsub();
    mediaUnsubs.length = 0;
    mediaLists.clear();
    mediaVals.clear();
    unbindAllP3Watches();
    colorGamutRequested = 0;
    surfaceGamutP3 = 0;
    glGamutApplied = false;
    wgpuGamutApplied = false;
  };
  H.mediaMatches = (q) => {
    if (mediaVals.has(q)) return mediaVals.get(q);
    const mq = mediaList(q);
    if (mediaVals.has(q)) return mediaVals.get(q);
    return !!(mq && mq.matches);
  };
  H.reduceTransparency = () => H.mediaMatches('(prefers-reduced-transparency: reduce)');
  H.increaseContrast = () => H.mediaMatches('(prefers-contrast: more)');
  if (typeof window !== 'undefined' && window.matchMedia) {
    for (const q of [
      '(prefers-color-scheme: dark)',
      '(prefers-reduced-transparency: reduce)',
      '(prefers-contrast: more)',
      '(prefers-reduced-motion: reduce)',
      // (what pointing devices the machine has, @hostapi.pointer_kinds and hover_kinds: asked again as one comes or goes)
      '(any-pointer: coarse)',
      '(any-pointer: fine)',
      '(any-hover: hover)',
      '(any-hover: none)',
      '(pointer: fine)',
      '(pointer: coarse)',
      '(hover: hover)',
    ]) {
      mediaList(q);
    }
  }
  H.gpuMs = () => -1;
  H.memBytes = () => (performance.memory ? performance.memory.usedJSHeapSize : 0);

  // ---- back ----
  // No system back gesture here (the page's own edge swipe is the app's): Alt+Left and a mouse's back button go
  // back, when the app takes it.
  let back = null, backOn = false;
  H.setBack = (b) => { back = b; };
  H.backEnabled = (on) => { backOn = on; };
  const goBack = (e) => {
    if (!back || !backOn) return false;
    e.preventDefault();
    back(2, 0, 1, 0);
    return true;
  };

  // A context lost (the GPU's process gone; a phone's browser takes it from a page sent behind): without
  // preventDefault the browser never gives it back, and paints the canvas white with its broken-canvas mark, over the
  // whole app. Given back, it holds nothing: all of it made again, the glyphs drawn again by the app as the generation
  // moves on, each picture decoded again and told again as it is uploaded (what draws it drawn again then).
  let contextLoser = null, contextAnew = false;
  const contextLost = (e) => {
    e.preventDefault();
    clearLayerReadReqs(true);
    inWin(0, resetPendingState);
    // (one lost by H.drive gives itself back; not within this event: allowed only once preventDefault has been seen)
    if (contextLoser) requestAnimationFrame(() => contextLoser.restoreContext());
  };
  const contextRestored = () => {
    // (the page's atlas made anew, one page, as every window's: what was in them is drawn again, textChanged)
    atlasPagesN = 1;
    atlasUsed = [[0, 0]];
    if (winsOpen) {
      for (let i = 0; i < MB_WINS; i++) {
        const s = wins[i];
        if (i === winActive || !s || s.closed || !s.gl || s.gl.isContextLost()) continue;
        if (s.atlasTex) s.gl.deleteTexture(s.atlasTex);
        s.atlasTex = atlasMake(s.gl, 1);
        s.cvOk = false;
        s.blPyCache = null;
      }
    }
    setupGL();
    glassLost();
    layers.clear();
    for (const sh of customShaders.values()) sh.prog = null;
    shaderVao = null;
    shaderF16Ok = null;
    meshProg = null;
    meshVao = null;
    meshVbo = null;
    meshIbo = null;
    meshLoc = null;
    // (no segsTex)
    uploadedFor = -1;
    textChanged();
    for (const s of streams.values()) { s.tex = null; uploadStream(s); }
    for (const [id, im] of images) {
      if (im.state !== 1 && !im.lostRecoverable && !(im.state === 0 && (im.bytes || im.blob || im.pdf))) continue;
      im.gen = (im.gen || 0) + 1;
      Object.assign(im, { state: 0, tex: null, lostRecoverable: false });
      told.delete(OUTSIDE_IMAGE + ':' + id);
      invalidatePopupImage(id);
      if (im.pdf) {
        enqueuePdfPage(id, im);
      } else {
        decodeImage(id, im.bytes || im.blob, im.maxPx);
      }
    }
    contextLoser = null;
    contextAnew = true;
    if (outside) outside(OUTSIDE_GPU_RESET, 0, 0);
    H.requestFrame();
  };
  // (@hostapi.drive: 10 the context lost as a browser loses it, and given back; 11 whether it has been)
  H.drive = (kind) => renderBackend.drive(kind);

  // ---- terminals (packages/hostapi/src/terminal.pion, ghostty-vt.wasm) ----
  const WEB_TERM_SCROLLBACK = 4 * 1024 * 1024;
  let vt = null, vtScratch = 0, vtWideLsb = 42;
  const terms = new Map();
  let nextTermId = 1;
  const utf8Dec = typeof TextDecoder !== 'undefined' ? new TextDecoder() : null;
  const utf8Decode = (bytes) => {
    if (utf8Dec) return utf8Dec.decode(bytes);
    let s = '';
    for (let i = 0; i < bytes.length; i++) s += String.fromCharCode(bytes[i]);
    return decodeURIComponent(escape(s));
  };
  let vtAsked = null;
  function ensureVt() {
    if (vt) return Promise.resolve(vt);
    if (vtAsked) return vtAsked;
    if (globalThis.__mbrender || typeof WebAssembly === 'undefined' || typeof fetch === 'undefined' || typeof URL === 'undefined') {
      return Promise.resolve(null);
    }
    try {
      const vtBase = hostScriptSrc || location.href;
      const u = new URL('ghostty-vt.wasm', vtBase);
      const q = new URL(vtBase, location.href).search;
      if (q) u.search = q;
      vtAsked = fetch(u)
        .then((r) => (r.ok && !(r.headers.get('content-type') || '').includes('text/html') ? r.arrayBuffer() : null))
        .then((b) => {
          if (!b || b.byteLength < 8) return null;
          const hdr = new Uint8Array(b, 0, 4);
          if (hdr[0] !== 0 || hdr[1] !== 0x61 || hdr[2] !== 0x73 || hdr[3] !== 0x6d) return null;
          return WebAssembly.instantiate(b, {});
        })
        .then((res) => {
          if (!res) return null;
          const x = res.instance.exports;
          const s = x.ghostty_alloc(0, 4096);
          if (!s) return null;
          vt = x;
          vtScratch = s;
          try {
            const p = x.ghostty_type_json();
            const m = new Uint8Array(x.memory.buffer);
            let e = p;
            while (m[e] !== 0) e++;
            const tj = JSON.parse(utf8Decode(m.subarray(p, e)));
            const lsb = tj?.types?.GhosttyCell?.bits?.wide?.lsb;
            if (typeof lsb === 'number') vtWideLsb = lsb;
          } catch (_) {}
          return vt;
        })
        .then((loaded) => {
          if (!loaded) vtAsked = null;
          return loaded;
        })
        .catch(() => {
          vtAsked = null;
          return null;
        });
      return vtAsked;
    } catch (_) {
      vtAsked = null;
      return Promise.resolve(null);
    }
  }

  function vtModes(t) {
    const dv = new DataView(vt.memory.buffer);
    const m8 = new Uint8Array(vt.memory.buffer);
    const mc = vtScratch + 440;
    const askMode = (code) => {
      dv.setUint16(mc, code, true);
      m8[mc + 2] = 0;
      return vt.ghostty_terminal_get(t.term, 30, mc) === 0 && m8[mc + 2] !== 0;
    };
    let m = 0;
    if (askMode(1)) m |= 1;
    if (askMode(2004)) m |= 2;
    m8[vtScratch] = 0;
    if (vt.ghostty_terminal_get(t.term, 11, vtScratch) === 0 && m8[vtScratch] !== 0) m |= 4;
    dv.setInt32(vtScratch, 0, true);
    if (vt.ghostty_terminal_get(t.term, 6, vtScratch) === 0 && dv.getInt32(vtScratch, true) === 1) m |= 8;
    if (askMode(1007)) m |= 16;
    if (askMode(1004)) m |= 32;
    if (vt.ghostty_terminal_get(t.term, 31, vtScratch + 112) === 0) m |= 64;
    m8[vtScratch] = 1;
    if (vt.ghostty_terminal_get(t.term, 32, vtScratch) !== 0 || m8[vtScratch] !== 0) m |= 128;
    return m;
  }

  function initVtTermObj(cols, rows) {
    if (!vt) return null;
    const c = cols > 0 ? cols : 1;
    const r = rows > 0 ? rows : 1;
    if (vt.ghostty_terminal_new(0, vtScratch, c, r) !== 0) return null;
    const term = new DataView(vt.memory.buffer).getUint32(vtScratch, true);
    if (vt.ghostty_render_state_new(0, vtScratch) !== 0) {
      vt.ghostty_terminal_free(term);
      return null;
    }
    const render = new DataView(vt.memory.buffer).getUint32(vtScratch, true);
    if (vt.ghostty_render_state_row_iterator_new(0, vtScratch) !== 0) {
      vt.ghostty_render_state_free(render);
      vt.ghostty_terminal_free(term);
      return null;
    }
    const rowIt = new DataView(vt.memory.buffer).getUint32(vtScratch, true);
    if (vt.ghostty_render_state_row_cells_new(0, vtScratch) !== 0) {
      vt.ghostty_render_state_row_iterator_free(rowIt);
      vt.ghostty_render_state_free(render);
      vt.ghostty_terminal_free(term);
      return null;
    }
    const cells = new DataView(vt.memory.buffer).getUint32(vtScratch, true);
    // (its scrollback: 4 MiB each, a page with a few terminals open not holding 16 each in the tab's memory)
    new DataView(vt.memory.buffer).setUint32(vtScratch, WEB_TERM_SCROLLBACK, true);
    vt.ghostty_terminal_set(term, 28, vtScratch);
    let mouse = 0, mouseEv = 0;
    if (vt.ghostty_mouse_encoder_new(0, vtScratch) === 0) {
      mouse = new DataView(vt.memory.buffer).getUint32(vtScratch, true);
      new Uint8Array(vt.memory.buffer)[vtScratch] = 1;
      vt.ghostty_mouse_encoder_set(mouse, 5, vtScratch);
    }
    if (vt.ghostty_mouse_event_new(0, vtScratch) === 0) {
      mouseEv = new DataView(vt.memory.buffer).getUint32(vtScratch, true);
    }
    return { term, render, rowIt, cells, mouse, mouseEv };
  }

  function vtWriteNow(t, data) {
    const n = data.length;
    if (n <= 2816) {
      new Uint8Array(vt.memory.buffer).set(data, vtScratch + 1280);
      vt.ghostty_terminal_vt_write(t.term, vtScratch + 1280, n);
    } else {
      const p = vt.ghostty_alloc(0, n);
      if (!p) return;
      new Uint8Array(vt.memory.buffer).set(data, p);
      vt.ghostty_terminal_vt_write(t.term, p, n);
      vt.ghostty_free(0, p, n);
    }
    t.mouseSynced = false;
  }

  H.termOpen = (cols, rows) => {
    const c = cols > 0 ? cols : 1;
    const r = rows > 0 ? rows : 1;
    if (!vt) {
      const id = nextTermId++;
      const entry = {
        term: 0, render: 0, rowIt: 0, cells: 0, mouse: 0, mouseEv: 0,
        pending: true, closed: false, initCols: c, initRows: r, cols: c, rows: r, pendingOps: [],
        dragActive: false, dragX0: 0, dragY0: 0, dragScreenX0: 0, dragScreenY0: 0,
        mouseSynced: false, mouseButtons: 0,
        buf: new Uint8Array(8192),
      };
      terms.set(id, entry);
      ensureVt().then((loaded) => {
        const cur = terms.get(id);
        if (!cur || !cur.pending) return;
        const objs = loaded ? initVtTermObj(cur.initCols, cur.initRows) : null;
        if (!objs) {
          cur.pending = false;
          cur.closed = true;
          cur.pendingOps.length = 0;
          H.requestFrame();
          return;
        }
        Object.assign(cur, objs);
        cur.pending = false;
        const ops = cur.pendingOps;
        cur.pendingOps = [];
        for (let i = 0; i < ops.length; i++) {
          const op = ops[i];
          if (op.op === 'write') vtWriteNow(cur, op.data);
          else if (op.op === 'resize') {
            vt.ghostty_terminal_resize(cur.term, op.cols, op.rows, op.cw, op.ch);
            cur.mouseSynced = false;
          } else if (op.op === 'scroll') vtScrollNow(cur, op.kind, op.value);
        }
        H.requestFrame();
      });
      return id;
    }
    const objs = initVtTermObj(c, r);
    if (!objs) return 0;
    const id = nextTermId++;
    terms.set(id, {
      ...objs,
      pending: false, closed: false, initCols: c, initRows: r, cols: c, rows: r, pendingOps: [],
      dragActive: false, dragX0: 0, dragY0: 0, dragScreenX0: 0, dragScreenY0: 0,
      mouseSynced: false, mouseButtons: 0,
      buf: new Uint8Array(8192),
    });
    return id;
  };

  H.termWrite = (id, data) => {
    const t = terms.get(id);
    if (!t || t.closed || !data || !data.length) return;
    if (t.pending) {
      t.pendingOps.push({ op: 'write', data: new Uint8Array(data) });
      return;
    }
    if (!vt) return;
    vtWriteNow(t, data);
  };

  H.termResize = (id, cols, rows, cw, ch) => {
    const t = terms.get(id);
    if (!t || t.closed) return;
    const c = cols > 0 ? cols : 1;
    const r = rows > 0 ? rows : 1;
    const w = cw > 0 ? cw : 8;
    const h = ch > 0 ? ch : 16;
    if (t.pending) {
      t.cols = c;
      t.rows = r;
      t.pendingOps.push({ op: 'resize', cols: c, rows: r, cw: w, ch: h });
      return;
    }
    if (!vt) return;
    vt.ghostty_terminal_resize(t.term, c, r, w, h);
    t.mouseSynced = false;
  };

  H.termModes = (id) => {
    const t = terms.get(id);
    if (t && t.closed) return -1;
    return t && !t.pending && vt ? vtModes(t) : 0;
  };

  H.termFrame = (id, flags) => {
    const t = terms.get(id);
    if (!t || t.pending || t.closed || !vt || vt.ghostty_render_state_update(t.render, t.term) !== 0) return new Uint8Array(0);
    let dv = new DataView(vt.memory.buffer);
    let m8 = new Uint8Array(vt.memory.buffer);
    if (flags & 1) {
      dv.setInt32(vtScratch, 2, true);
      vt.ghostty_render_state_set(t.render, 1, vtScratch);
    }
    vt.ghostty_render_state_get(t.render, 1, vtScratch);
    const cols = dv.getUint16(vtScratch, true);
    vt.ghostty_render_state_get(t.render, 2, vtScratch);
    const rows = dv.getUint16(vtScratch, true);
    vt.ghostty_render_state_get(t.render, 3, vtScratch);
    const dirty = dv.getInt32(vtScratch, true);

    m8[vtScratch] = 0;
    vt.ghostty_render_state_get(t.render, 11, vtScratch);
    const curVis = m8[vtScratch] !== 0;
    m8[vtScratch] = 0;
    vt.ghostty_render_state_get(t.render, 14, vtScratch);
    const curAt = m8[vtScratch] !== 0;
    m8[vtScratch] = 0;
    vt.ghostty_render_state_get(t.render, 12, vtScratch);
    const curBlink = m8[vtScratch] !== 0;
    dv.setInt32(vtScratch, 1, true);
    vt.ghostty_render_state_get(t.render, 10, vtScratch);
    const curStyle = dv.getInt32(vtScratch, true);
    let cx = 0, cy = 0, curWide = false;
    if (curAt) {
      vt.ghostty_render_state_get(t.render, 15, vtScratch);
      cx = dv.getUint16(vtScratch, true);
      vt.ghostty_render_state_get(t.render, 16, vtScratch);
      cy = dv.getUint16(vtScratch, true);
      m8[vtScratch] = 0;
      vt.ghostty_render_state_get(t.render, 17, vtScratch);
      curWide = m8[vtScratch] !== 0;
    }

    const hasFg = vt.ghostty_terminal_get(t.term, 18, vtScratch) === 0;
    const fgR = hasFg ? m8[vtScratch] : 0, fgG = hasFg ? m8[vtScratch + 1] : 0, fgB = hasFg ? m8[vtScratch + 2] : 0;
    const hasBg = vt.ghostty_terminal_get(t.term, 19, vtScratch) === 0;
    const bgR = hasBg ? m8[vtScratch] : 0, bgG = hasBg ? m8[vtScratch + 1] : 0, bgB = hasBg ? m8[vtScratch + 2] : 0;
    const hasCur = vt.ghostty_terminal_get(t.term, 20, vtScratch) === 0;
    const crR = hasCur ? m8[vtScratch] : 0, crG = hasCur ? m8[vtScratch + 1] : 0, crB = hasCur ? m8[vtScratch + 2] : 0;

    let curFlags = 0;
    if (curVis && curAt) curFlags |= 1;
    if (curBlink) curFlags |= 2;
    if (curWide) curFlags |= 4;
    if (hasCur) curFlags |= 8;
    if (hasFg) curFlags |= 16;
    if (hasBg) curFlags |= 32;

    const modes = vtModes(t);
    dv = new DataView(vt.memory.buffer);
    m8 = new Uint8Array(vt.memory.buffer);
    const sbAt = vtScratch + 16;
    dv.setBigUint64(sbAt, 0n, true);
    dv.setBigUint64(sbAt + 8, 0n, true);
    dv.setBigUint64(sbAt + 16, 0n, true);
    vt.ghostty_terminal_get(t.term, 9, sbAt);
    const sbTotal = Number(dv.getBigUint64(sbAt, true) & 0xffffffffn) >>> 0;
    const sbOffset = Number(dv.getBigUint64(sbAt + 8, true) & 0xffffffffn) >>> 0;
    const sbLen = Number(dv.getBigUint64(sbAt + 16, true) & 0xffffffffn) >>> 0;

    let out = t.buf;
    let at = 0;
    const need = (n) => {
      if (at + n <= out.length) return;
      let cap = out.length * 2;
      while (cap < at + n) cap *= 2;
      const nb = new Uint8Array(cap);
      nb.set(out.subarray(0, at));
      out = t.buf = nb;
    };
    const u8 = (v) => { need(1); out[at++] = v & 0xff; };
    const u16 = (v) => { need(2); out[at++] = v & 0xff; out[at++] = (v >>> 8) & 0xff; };
    const u32 = (v) => {
      need(4);
      out[at++] = v & 0xff;
      out[at++] = (v >>> 8) & 0xff;
      out[at++] = (v >>> 16) & 0xff;
      out[at++] = (v >>> 24) & 0xff;
    };

    u8(1);
    u8(dirty === 2 ? 2 : dirty === 1 ? 1 : 0);
    u16(cols);
    u16(rows);
    u16(cx);
    u16(cy);
    u8(curStyle >= 0 && curStyle <= 3 ? curStyle : 1);
    u8(curFlags);
    u16(modes);
    u8(fgR); u8(fgG); u8(fgB);
    u8(bgR); u8(bgG); u8(bgB);
    u8(crR); u8(crG); u8(crB);
    u8(0);
    u32(sbTotal);
    u32(sbOffset);
    u32(sbLen);
    const rowCountAt = at;
    u16(0);
    u32(0);

    let rowCount = 0;
    let havePalette = false;
    const palAt = vtScratch + 512;
    const rselAt = vtScratch + 256;
    const styleAt = vtScratch + 160;
    const gbufAt = vtScratch + 176;
    const utf8At = vtScratch + 192;
    const wideShift = BigInt(vtWideLsb);

    if (dirty !== 0) {
      dv.setUint32(vtScratch, t.rowIt, true);
      if (vt.ghostty_render_state_get(t.render, 4, vtScratch) === 0) {
        while (vt.ghostty_render_state_row_iterator_next_dirty(t.rowIt, vtScratch)) {
          dv = new DataView(vt.memory.buffer);
          m8 = new Uint8Array(vt.memory.buffer);
          const y = dv.getUint16(vtScratch, true);
          dv.setUint32(rselAt, 8, true);
          let selStart = 0xffff, selEnd = 0xffff;
          if (vt.ghostty_render_state_row_get(t.rowIt, 4, rselAt) === 0) {
            selStart = dv.getUint16(rselAt + 4, true);
            selEnd = dv.getUint16(rselAt + 6, true);
          }
          u16(y);
          u16(selStart);
          u16(selEnd);
          const cellCountAt = at;
          u16(0);
          let cellCount = 0;

          dv.setUint32(vtScratch, t.cells, true);
          if (vt.ghostty_render_state_row_get(t.rowIt, 3, vtScratch) === 0) {
            let col = 0;
            while (vt.ghostty_render_state_row_cells_next(t.cells)) {
              const cellX = col++;
              let wide = 0;
              if (vt.ghostty_render_state_row_cells_get(t.cells, 1, vtScratch) === 0) {
                const raw = dv.getBigUint64(vtScratch, true);
                wide = Number((raw >> wideShift) & 3n);
              }
              if (wide === 2 || wide === 3) continue;

              dv.setUint32(gbufAt, utf8At, true);
              dv.setUint32(gbufAt + 4, 64, true);
              dv.setUint32(gbufAt + 8, 0, true);
              let glen = vt.ghostty_render_state_row_cells_get(t.cells, 9, gbufAt) === 0 ? dv.getUint32(gbufAt + 8, true) : 0;
              if (glen === 1 && m8[utf8At] === 0x20) glen = 0;
              if (glen > 64) glen = 64;

              m8.fill(0, styleAt, styleAt + 16);
              vt.ghostty_render_state_row_cells_get(t.cells, 2, styleAt);
              const sflagsBase = dv.getUint16(styleAt + 12, true) & 0x07ff;

              const cellFg = vt.ghostty_render_state_row_cells_get(t.cells, 6, vtScratch) === 0;
              const cfR = cellFg ? m8[vtScratch] : 0, cfG = cellFg ? m8[vtScratch + 1] : 0, cfB = cellFg ? m8[vtScratch + 2] : 0;
              const cellBg = vt.ghostty_render_state_row_cells_get(t.cells, 5, vtScratch) === 0;
              const cbR = cellBg ? m8[vtScratch] : 0, cbG = cellBg ? m8[vtScratch + 1] : 0, cbB = cellBg ? m8[vtScratch + 2] : 0;

              let cellUl = false, cuR = 0, cuG = 0, cuB = 0;
              const ulTag = m8[styleAt + 8];
              if (ulTag === 2) {
                cuR = m8[styleAt + 9]; cuG = m8[styleAt + 10]; cuB = m8[styleAt + 11];
                cellUl = true;
              } else if (ulTag === 1) {
                if (!havePalette) havePalette = vt.ghostty_render_state_get(t.render, 9, palAt) === 0;
                if (havePalette) {
                  const idx = m8[styleAt + 9] * 3;
                  cuR = m8[palAt + idx]; cuG = m8[palAt + idx + 1]; cuB = m8[palAt + idx + 2];
                  cellUl = true;
                }
              }

              if (glen === 0 && !cellBg && (sflagsBase & (16 | 64 | 128 | 0x0700)) === 0) continue;
              let sflags = sflagsBase;
              if (cellFg) sflags |= 2048;
              if (cellBg) sflags |= 4096;
              if (cellUl) sflags |= 8192;

              u16(cellX);
              u8(wide === 1 ? 2 : 1);
              u8(glen);
              u16(sflags);
              if (cellFg) { u8(cfR); u8(cfG); u8(cfB); }
              if (cellBg) { u8(cbR); u8(cbG); u8(cbB); }
              if (cellUl) { u8(cuR); u8(cuG); u8(cuB); }
              if (glen > 0) {
                need(glen);
                out.set(m8.subarray(utf8At, utf8At + glen), at);
                at += glen;
              }
              cellCount++;
            }
          }
          out[cellCountAt] = cellCount & 0xff;
          out[cellCountAt + 1] = (cellCount >>> 8) & 0xff;
          rowCount++;
        }
      }
    }

    vt.ghostty_render_state_clean(t.render);
    out[rowCountAt] = rowCount & 0xff;
    out[rowCountAt + 1] = (rowCount >>> 8) & 0xff;
    return out.slice(0, at);
  };

  // (the viewport moved: kind 0 by `value` rows, 1 to the top, 2 to the foot, 3 to row `value`)
  function vtScrollNow(t, kind, value) {
    const svAt = vtScratch + 88;
    const dv = new DataView(vt.memory.buffer);
    new Uint8Array(vt.memory.buffer).fill(0, svAt, svAt + 24);
    if (kind === 0) {
      dv.setInt32(svAt, 2, true);
      dv.setInt32(svAt + 8, value | 0, true);
    } else if (kind === 1) {
      dv.setInt32(svAt, 0, true);
    } else if (kind === 2) {
      dv.setInt32(svAt, 1, true);
    } else if (kind === 3) {
      dv.setInt32(svAt, 3, true);
      dv.setUint32(svAt + 8, value > 0 ? value >>> 0 : 0, true);
    } else {
      return;
    }
    vt.ghostty_terminal_scroll_viewport(t.term, svAt);
  }

  H.termScroll = (id, kind, value) => {
    const t = terms.get(id);
    if (!t || t.closed) return;
    // (one still loading scrolls once it has, in turn with what was written to it)
    if (t.pending) {
      t.pendingOps.push({ op: 'scroll', kind, value });
      return;
    }
    if (!vt) return;
    vtScrollNow(t, kind, value);
  };

  H.termSelect = (id, kind, x0, y0, x1, y1) => {
    const t = terms.get(id);
    if (!t || t.pending || t.closed || !vt) return 0;
    const selAt = vtScratch + 112;
    if (kind === 0) {
      t.dragActive = false;
      vt.ghostty_terminal_set(t.term, 22, 0);
      return 0;
    }
    if (kind === 4) {
      t.dragActive = false;
      new Uint8Array(vt.memory.buffer).fill(0, selAt, selAt + 20);
      return vt.ghostty_terminal_select_all(t.term, selAt) === 0 && vt.ghostty_terminal_set(t.term, 22, selAt) === 0 ? 1 : 0;
    }
    const dv = new DataView(vt.memory.buffer);
    const m8 = new Uint8Array(vt.memory.buffer);
    vt.ghostty_terminal_get(t.term, 1, vtScratch);
    const cols = Math.max(1, dv.getUint16(vtScratch, true));
    vt.ghostty_terminal_get(t.term, 2, vtScratch);
    const rows = Math.max(1, dv.getUint16(vtScratch, true));
    const clamp = (v, lim) => (v <= 0 ? 0 : v >= lim ? lim - 1 : v | 0);
    const cx0 = clamp(x0, cols), cy0 = clamp(y0, rows);
    const cx1 = clamp(x1, cols), cy1 = clamp(y1, rows);

    const p0At = vtScratch + 40;
    const p1At = vtScratch + 64;
    const optAt = vtScratch + 136;
    m8.fill(0, p0At, p0At + 48);
    dv.setInt32(p0At, 1, true);
    dv.setUint16(p0At + 8, cx0, true);
    dv.setUint32(p0At + 12, cy0, true);

    if (kind === 2 || kind === 3) {
      t.dragActive = false;
      m8.fill(0, optAt, optAt + 24);
      if (vt.ghostty_terminal_grid_ref(t.term, p0At, optAt + 4) !== 0) return 0;
      dv.setUint32(optAt, kind === 2 ? 20 : 24, true);
      m8.fill(0, selAt, selAt + 20);
      const rc = kind === 2
        ? vt.ghostty_terminal_select_word(t.term, optAt, selAt)
        : vt.ghostty_terminal_select_line(t.term, optAt, selAt);
      return rc === 0 && vt.ghostty_terminal_set(t.term, 22, selAt) === 0 ? 1 : 0;
    }

    if (kind === 1) {
      if (!t.dragActive || t.dragX0 !== x0 || t.dragY0 !== y0) {
        const sbAt = vtScratch + 16;
        dv.setBigUint64(sbAt + 8, 0n, true);
        vt.ghostty_terminal_get(t.term, 9, sbAt);
        const sbOff = Number(dv.getBigUint64(sbAt + 8, true) & 0xffffffffn) >>> 0;
        t.dragX0 = x0;
        t.dragY0 = y0;
        t.dragScreenX0 = cx0;
        t.dragScreenY0 = sbOff + cy0;
        t.dragActive = true;
      }
      m8.fill(0, p0At, p0At + 48);
      dv.setInt32(p0At, 2, true);
      dv.setUint16(p0At + 8, t.dragScreenX0, true);
      dv.setUint32(p0At + 12, t.dragScreenY0 >>> 0, true);
      dv.setInt32(p1At, 1, true);
      dv.setUint16(p1At + 8, cx1, true);
      dv.setUint32(p1At + 12, cy1, true);
      m8.fill(0, selAt, selAt + 20);
      if (vt.ghostty_terminal_grid_ref(t.term, p0At, selAt) !== 0) return 0;
      if (vt.ghostty_terminal_grid_ref(t.term, p1At, selAt + 8) !== 0) return 0;
      return vt.ghostty_terminal_set(t.term, 22, selAt) === 0 ? 1 : 0;
    }
    return 0;
  };

  function vtReadRenderText(t, selOnly) {
    if (vt.ghostty_render_state_update(t.render, t.term) !== 0) return '';
    let dv = new DataView(vt.memory.buffer);
    let m8 = new Uint8Array(vt.memory.buffer);
    dv.setUint32(vtScratch, t.rowIt, true);
    if (vt.ghostty_render_state_get(t.render, 4, vtScratch) !== 0) return '';
    const rselAt = vtScratch + 256;
    const gbufAt = vtScratch + 176;
    const utf8At = vtScratch + 192;
    const wideShift = BigInt(vtWideLsb);
    const lines = [];
    while (vt.ghostty_render_state_row_iterator_next(t.rowIt)) {
      dv = new DataView(vt.memory.buffer);
      m8 = new Uint8Array(vt.memory.buffer);
      let s0 = 0, s1 = 0xfffe;
      if (selOnly) {
        dv.setUint32(rselAt, 8, true);
        if (vt.ghostty_render_state_row_get(t.rowIt, 4, rselAt) !== 0) continue;
        s0 = dv.getUint16(rselAt + 4, true);
        s1 = dv.getUint16(rselAt + 6, true);
      }
      dv.setUint32(vtScratch, t.cells, true);
      if (vt.ghostty_render_state_row_get(t.rowIt, 3, vtScratch) !== 0) continue;
      let col = 0;
      let line = '';
      while (vt.ghostty_render_state_row_cells_next(t.cells)) {
        const cx = col++;
        if (cx < s0 || cx > s1) continue;
        if (vt.ghostty_render_state_row_cells_get(t.cells, 1, vtScratch) === 0) {
          const wide = Number((dv.getBigUint64(vtScratch, true) >> wideShift) & 3n);
          if (wide === 2 || wide === 3) continue;
        }
        dv.setUint32(gbufAt, utf8At, true);
        dv.setUint32(gbufAt + 4, 64, true);
        dv.setUint32(gbufAt + 8, 0, true);
        const glen = vt.ghostty_render_state_row_cells_get(t.cells, 9, gbufAt) === 0 ? dv.getUint32(gbufAt + 8, true) : 0;
        line += glen > 0 ? utf8Decode(m8.subarray(utf8At, utf8At + Math.min(glen, 64))) : ' ';
      }
      lines.push(line.replace(/ +$/, ''));
    }
    while (!selOnly && lines.length > 0 && lines[lines.length - 1] === '') lines.pop();
    return lines.join('\n');
  }

  H.termText = (id, sel) => {
    const t = terms.get(id);
    if (!t || t.pending || t.closed || !vt) return '';
    const selAt = vtScratch + 112;
    if (sel !== 0 && vt.ghostty_terminal_get(t.term, 31, selAt) !== 0) return '';
    // Use formatter for selections if compiled into Wasm; for sel===0 (current viewport) or prebuilt wasm32 without
    // formatter, read viewport rows cleanly from render state so scrollback history is not dumped into "Copy Screen".
    if (sel !== 0 && vt.ghostty_formatter_terminal_new && vt.ghostty_formatter_terminal_new(0, vtScratch, t.term) === 0) {
      let dv = new DataView(vt.memory.buffer);
      let m8 = new Uint8Array(vt.memory.buffer);
      const fmt = dv.getUint32(vtScratch, true);
      m8[vtScratch] = 1;
      vt.ghostty_formatter_set(fmt, 3, vtScratch);
      vt.ghostty_formatter_set(fmt, 2, vtScratch);
      vt.ghostty_formatter_set(fmt, 4, selAt);
      let s = '';
      if (vt.ghostty_formatter_format_alloc(fmt, 0, vtScratch, vtScratch + 4) === 0) {
        dv = new DataView(vt.memory.buffer);
        m8 = new Uint8Array(vt.memory.buffer);
        const ptr = dv.getUint32(vtScratch, true);
        const len = dv.getUint32(vtScratch + 4, true);
        if (ptr && len) s = utf8Decode(m8.subarray(ptr, ptr + len));
        vt.ghostty_free(0, ptr, len);
      }
      vt.ghostty_formatter_free(fmt);
      return s;
    }
    return vtReadRenderText(t, sel !== 0);
  };

  H.termMouse = (id, action, button, mods, x, y, w, h, cw, ch) => {
    const t = terms.get(id);
    if (!t || t.pending || t.closed || !vt || !t.mouse || !t.mouseEv) return new Uint8Array(0);
    if (action !== 2 || !t.mouseSynced) {
      vt.ghostty_mouse_encoder_set_from_terminal(t.mouse, t.term);
      t.mouseSynced = true;
    }
    if (button >= 1 && button <= 3) {
      if (action === 0) t.mouseButtons |= 1 << button;
      else if (action === 1) t.mouseButtons &= ~(1 << button);
    }
    const dv = new DataView(vt.memory.buffer);
    const m8 = new Uint8Array(vt.memory.buffer);
    m8[vtScratch] = t.mouseButtons !== 0 ? 1 : 0;
    vt.ghostty_mouse_encoder_set(t.mouse, 4, vtScratch);

    const szAt = vtScratch + 264;
    m8.fill(0, szAt, szAt + 36);
    dv.setUint32(szAt, 36, true);
    dv.setUint32(szAt + 4, w > 0 ? w : 1, true);
    dv.setUint32(szAt + 8, h > 0 ? h : 1, true);
    dv.setUint32(szAt + 12, cw > 0 ? cw : 1, true);
    dv.setUint32(szAt + 16, ch > 0 ? ch : 1, true);
    vt.ghostty_mouse_encoder_set(t.mouse, 3, szAt);

    vt.ghostty_mouse_event_set_action(t.mouseEv, action === 1 ? 1 : action === 2 ? 2 : 0);
    if (button >= 1 && button <= 11) vt.ghostty_mouse_event_set_button(t.mouseEv, button);
    else vt.ghostty_mouse_event_clear_button(t.mouseEv);
    vt.ghostty_mouse_event_set_mods(t.mouseEv, mods & 0x0f);
    const posAt = vtScratch + 432;
    dv.setFloat32(posAt, x < 0 ? 0 : x, true);
    dv.setFloat32(posAt + 4, y < 0 ? 0 : y, true);
    vt.ghostty_mouse_event_set_position(t.mouseEv, posAt);

    const outAt = vtScratch + 304;
    dv.setUint32(vtScratch, 0, true);
    if (vt.ghostty_mouse_encoder_encode(t.mouse, t.mouseEv, outAt, 128, vtScratch) !== 0) return new Uint8Array(0);
    const written = new DataView(vt.memory.buffer).getUint32(vtScratch, true);
    if (!written) return new Uint8Array(0);
    return new Uint8Array(vt.memory.buffer).slice(outAt, outAt + written);
  };

  H.termClose = (id) => {
    const t = terms.get(id);
    if (!t) return;
    terms.delete(id);
    if (t.pending || t.closed || !vt) return;
    if (t.mouseEv) vt.ghostty_mouse_event_free(t.mouseEv);
    if (t.mouse) vt.ghostty_mouse_encoder_free(t.mouse);
    vt.ghostty_render_state_row_cells_free(t.cells);
    vt.ghostty_render_state_row_iterator_free(t.rowIt);
    vt.ghostty_render_state_free(t.render);
    vt.ghostty_terminal_free(t.term);
    terms.delete(id);
  };

  // ---- WebGPU lazy companion loader, unified preprobe & bridge ----
  const WGPU_TEX_COPY_SRC = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.COPY_SRC : 0x01;
  const WGPU_TEX_COPY_DST = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.COPY_DST : 0x02;
  const WGPU_TEX_RENDER = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.RENDER_ATTACHMENT : 0x10;
  const WGPU_MODULE_ABI = 3;
  function destroyWgpuTex(tex) {
    if (!tex) return;
    if (wgpuState && wgpuState.cancelPendingMipmap) wgpuState.cancelPendingMipmap(tex);
    try { tex.destroy(); } catch {}
  }
  const WGPU_MOD_REQUIRED_FNS = [
    'compileCoreShader',
    'createWebGPUBackend',
    'destroyWgpuWin',
    'destroyWgpuDevice',
    'wgpuUploadRgbaTexture',
    'wgpuUploadBitmapTexture',
    'wgpuUploadStream',
    'wgpuPutGlyph',
    'wgpuAtlasPut',
    'wgpuAtlasResizePages',
    'wgpuLayerRender',
    'wgpuLayerReadRgbaAsync',
    'wgpuSetupPopupWindow',
  ];
  let wgpuMod = null, wgpuFactory = null, wgpuFactoryAbi = null, activeInitCancel = null;

  function destroyDeviceOnce(dev) {
    if (!dev || dev.__invarDestroyed) return;
    dev.__invarDestroyed = true;
    try { dev.destroy(); } catch {}
  }

  function instantiateWgpuModule(factory) {
    if (wgpuMod) return wgpuMod;
    if (typeof factory !== 'function') return null;
    let mod = null;
    try {
      mod = factory(createWgpuBridge());
    } catch {
      return null;
    }
    if (!mod || typeof mod !== 'object') return null;
    for (let i = 0; i < WGPU_MOD_REQUIRED_FNS.length; i++) {
      if (typeof mod[WGPU_MOD_REQUIRED_FNS[i]] !== 'function') return null;
    }
    wgpuMod = mod;
    return wgpuMod;
  }

  function acceptWgpuFactory(abi, factory) {
    if (typeof factory !== 'function') return;
    if (fallbackLocked || stopped || activeBackendKind === 'webgl2' || activeBackendKind === 'none') return;
    if (wgpuPreprobe && wgpuPreprobe.settled) return;
    wgpuFactoryAbi = abi;
    wgpuFactory = factory;
    if (wgpuPreprobe && !wgpuPreprobe.settled && typeof wgpuPreprobe.onCompanion === 'function') {
      wgpuPreprobe.onCompanion(
        abi === WGPU_MODULE_ABI
          ? { ok: true, factory }
          : { ok: false, reason: 'wgpu-module-abi-mismatch' }
      );
    }
  }
  H._registerWebGPUFactory = (abi, factory) => {
    acceptWgpuFactory(abi, factory);
  };
  if (typeof globalThis !== 'undefined' && globalThis.__invarPendingWebGPU) {
    const pend = globalThis.__invarPendingWebGPU;
    try { delete globalThis.__invarPendingWebGPU; } catch { globalThis.__invarPendingWebGPU = null; }
    if (pend && typeof pend.factory === 'function') {
      acceptWgpuFactory(pend.abi, pend.factory);
    }
  }

  function resolveWgpuCompanionUrl() {
    const pageHref = typeof location !== 'undefined' && location.href ? String(location.href) : '';
    let pageOrigin = (typeof location !== 'undefined' && location.origin && location.origin !== 'null')
      ? String(location.origin)
      : '';
    if (!pageOrigin && pageHref && typeof URL === 'function') {
      try {
        const o = new URL(pageHref).origin;
        if (o && o !== 'null') pageOrigin = o;
      } catch {}
    }
    const inlineRaw = typeof globalThis !== 'undefined' && typeof globalThis.__invarWebgpuUrl === 'string'
      ? globalThis.__invarWebgpuUrl.trim()
      : '';
    if (inlineRaw) {
      if (typeof URL !== 'function') return null;
      try {
        const resolved = pageHref ? new URL(inlineRaw, pageHref) : new URL(inlineRaw);
        if (resolved.protocol !== 'http:' && resolved.protocol !== 'https:' && resolved.protocol !== 'file:') {
          return null;
        }
        if (pageOrigin && resolved.origin !== pageOrigin) {
          return null;
        }
        return resolved.href;
      } catch {
        return null;
      }
    }
    if (hostScriptSrc && typeof URL === 'function') {
      try {
        const base = pageHref ? new URL(hostScriptSrc, pageHref) : new URL(hostScriptSrc);
        const target = new URL('./host_webgpu.js', base);
        if (base.search) target.search = base.search;
        return target.href;
      } catch {}
    }
    return './host_webgpu.js';
  }

  function wgpuCheckLimits(lim) {
    if (!lim) return false;
    const maxTex2dLim = lim.maxTextureDimension2D || 0;
    const maxLayersLim = lim.maxTextureArrayLayers || 0;
    const maxStorageLim = lim.maxStorageBufferBindingSize || 0;
    const maxUniformLim = lim.maxUniformBufferBindingSize || 0;
    const maxBufLim = lim.maxBufferSize || 0;
    return maxTex2dLim >= 4096 && maxLayersLim >= 2 && maxStorageLim >= 65536 && maxUniformLim >= 64 && maxBufLim >= 262144;
  }

  function wgpuReserveImageBudget(im, needBytes) {
    if (im && im.cpuPixelsOwned && im.cpuPixels) {
      cpuImagePixelsBytes = Math.max(0, cpuImagePixelsBytes - im.cpuPixels.byteLength);
      im.cpuPixels = null;
      im.cpuPixelsOwned = false;
    }
    if (cpuImagePixelsBytes + needBytes <= CPU_IMAGE_PIXELS_BUDGET) {
      cpuImagePixelsBytes += needBytes;
      return 'ok';
    }
    // Never evict cpuPixels from live ready images; fall back to WebGL2 (FBO readback) so all images stay readable.
    if (im) {
      im.state = 0;
      im.lostRecoverable = true;
    }
    if (!fallbackLocked && !stopped && activeBackendKind === 'webgpu') {
      inWin(0, () => fallbackToWebGL2('wgpu-image-pixels-budget', true));
      return 'fallback';
    }
    return 'fail';
  }

  function cancelWgpuPreprobe() {
    if (activeInitCancel) {
      const fn = activeInitCancel;
      activeInitCancel = null;
      fn({ cancelled: true });
    }
    if (!wgpuPreprobe) return;
    const tok = wgpuPreprobe;
    wgpuPreprobe = null;
    tok.cancelled = true;
    tok.onCompanion = null;
    if (tok.timer) {
      clearTimeout(tok.timer);
      tok.timer = 0;
    }
    if (tok.script) {
      tok.script.onload = null;
      tok.script.onerror = null;
      tok.script = null;
    }
    if (tok.device) {
      const dev = tok.device;
      tok.device = null;
      destroyDeviceOnce(dev);
    }
    if (!tok.settled && typeof tok.settle === 'function') {
      tok.settle({ ok: false, reason: 'wgpu-cancelled' });
    }
  }

  const WGPU_SOFTWARE_ADAPTER_RE = /llvmpipe|swiftshader|lavapipe|microsoft basic render/i;
  function safeNavigatorGpu() {
    try {
      const gpu = typeof navigator !== 'undefined' ? navigator.gpu : null;
      if (!gpu || typeof gpu.requestAdapter !== 'function') return null;
      return gpu;
    } catch {
      return null;
    }
  }
  function isSoftwareFallbackAdapter(adapter) {
    if (!adapter) return false;
    if (adapter.isFallbackAdapter === true) return true;
    const info = adapter.info;
    if (info && typeof info === 'object') {
      if (info.isFallbackAdapter === true) return true;
      const fields = [info.vendor, info.architecture, info.device, info.description];
      for (let i = 0; i < fields.length; i++) {
        if (typeof fields[i] === 'string' && WGPU_SOFTWARE_ADAPTER_RE.test(fields[i])) return true;
      }
    }
    return false;
  }

  function startWgpuPreprobe() {
    if (wgpuPreprobe || fallbackLocked || stopped || !wantsWebGPU()) return wgpuPreprobe;
    const gpu = safeNavigatorGpu();
    if (!gpu) {
      return null;
    }
    const rawTo = Number(H.env('INVAR_WEBGPU_TIMEOUT_MS'));
    const timeoutMs = Number.isFinite(rawTo) && rawTo > 0 ? rawTo : 3000;
    let resolveFn = null;
    const token = {
      settled: false,
      cancelled: false,
      timedOut: false,
      timer: 0,
      device: null,
      script: null,
      promise: null,
      settle: null,
      onCompanion: null,
    };
    token.promise = new Promise((resolve) => { resolveFn = resolve; });
    token.settle = (res) => {
      if (token.settled) {
        if (res && res.device) destroyDeviceOnce(res.device);
        return;
      }
      token.settled = true;
      token.onCompanion = null;
      if (token.timer) {
        clearTimeout(token.timer);
        token.timer = 0;
      }
      if (token.script) {
        token.script.onload = null;
        token.script.onerror = null;
        token.script = null;
      }
      if (!res || !res.ok) {
        if (token.device) {
          const d = token.device;
          token.device = null;
          destroyDeviceOnce(d);
        }
        if (res && res.device) destroyDeviceOnce(res.device);
      }
      resolveFn(res);
    };
    token.promise.catch(() => {});
    wgpuPreprobe = token;

    let deviceReady = null;
    let companionReady = null;
    let compileStarted = false;

    const tryCompileCore = () => {
      if (compileStarted || token.settled || token.cancelled || stopped) return;
      if (!deviceReady || !companionReady) return;
      compileStarted = true;
      let compilePromise = null;
      try {
        compilePromise = companionReady.compileCoreShader(deviceReady.device);
      } catch {
        token.settle({ ok: false, reason: 'wgpu-shader-compile-error' });
        return;
      }
      Promise.resolve(compilePromise).then((shaderRes) => {
        if (token.settled || token.cancelled || stopped) return;
        if (!shaderRes || !shaderRes.ok) {
          token.settle({ ok: false, reason: (shaderRes && shaderRes.reason) || 'wgpu-shader-compile-error' });
          return;
        }
        token.settle({
          ok: true,
          adapter: deviceReady.adapter,
          device: deviceReady.device,
          coreMod: shaderRes.mod,
          surfFmt: deviceReady.surfFmt,
        });
      }, () => {
        if (token.settled || token.cancelled || stopped) return;
        token.settle({ ok: false, reason: 'wgpu-shader-compile-error' });
      });
    };

    token.onCompanion = (res) => {
      if (token.settled || token.cancelled || stopped) return;
      if (!res || !res.ok || typeof res.factory !== 'function') {
        token.settle({ ok: false, reason: (res && res.reason) || 'wgpu-module-load-error' });
        return;
      }
      const mod = instantiateWgpuModule(res.factory);
      if (!mod) {
        token.settle({ ok: false, reason: 'wgpu-module-load-error' });
        return;
      }
      companionReady = mod;
      tryCompileCore();
    };

    // Shared timeout across device probe + companion load + core WGSL compilation.
    token.timer = setTimeout(() => {
      token.timedOut = true;
      token.timer = 0;
      token.settle({ ok: false, reason: 'wgpu-timeout' });
    }, timeoutMs);

    // Branch A: Companion module load (or reuse preloaded factory).
    if (wgpuFactory) {
      token.onCompanion(
        wgpuFactoryAbi === WGPU_MODULE_ABI
          ? { ok: true, factory: wgpuFactory }
          : { ok: false, reason: 'wgpu-module-abi-mismatch' }
      );
    } else if (typeof document === 'undefined' || typeof document.createElement !== 'function') {
      token.settle({ ok: false, reason: 'wgpu-module-load-error' });
    } else {
      const url = resolveWgpuCompanionUrl();
      if (!url) {
        token.settle({ ok: false, reason: 'wgpu-module-load-error' });
      } else {
        try {
          const sc = document.createElement('script');
          token.script = sc;
          sc.async = true;
          sc.src = url;
          sc.onload = () => {
            if (token.settled || token.cancelled || stopped) return;
            if (wgpuFactory) {
              token.onCompanion(
                wgpuFactoryAbi === WGPU_MODULE_ABI
                  ? { ok: true, factory: wgpuFactory }
                  : { ok: false, reason: 'wgpu-module-abi-mismatch' }
              );
            } else {
              token.settle({ ok: false, reason: 'wgpu-module-load-error' });
            }
          };
          sc.onerror = () => {
            if (token.settled || token.cancelled || stopped) return;
            token.settle({ ok: false, reason: 'wgpu-module-load-error' });
          };
          const parent = document.head || document.documentElement || document.body;
          if (!parent || typeof parent.appendChild !== 'function') {
            token.settle({ ok: false, reason: 'wgpu-module-load-error' });
          } else {
            parent.appendChild(sc);
          }
        } catch {
          token.settle({ ok: false, reason: 'wgpu-module-load-error' });
        }
      }
    }

    // Branch B: Parallel adapter/device probe (skipped if Branch A already settled synchronously).
    if (!token.settled && !token.cancelled && !stopped) {
      (async () => {
        try {
          let adapter = null;
          try {
            adapter = await gpu.requestAdapter({ powerPreference: 'high-performance' });
          } catch {
            token.settle({ ok: false, reason: 'wgpu-adapter-error' });
            return;
          }
          if (token.settled || token.cancelled || stopped) return;
          if (!adapter) {
            try {
              adapter = await gpu.requestAdapter({});
            } catch {
              token.settle({ ok: false, reason: 'wgpu-adapter-error' });
              return;
            }
          }
          if (token.settled || token.cancelled || stopped) return;
          if (!adapter) {
            token.settle({ ok: false, reason: 'wgpu-no-adapter' });
            return;
          }
          const rawReq = rawRequestedBackend();
          if ((!rawReq || rawReq === 'auto') && isSoftwareFallbackAdapter(adapter)) {
            token.settle({ ok: false, reason: 'wgpu-fallback-adapter' });
            return;
          }
          if (adapter.limits && !wgpuCheckLimits(adapter.limits)) {
            token.settle({ ok: false, reason: 'wgpu-limits-insufficient' });
            return;
          }
          let device = null;
          try {
            device = await adapter.requestDevice();
          } catch {
            token.settle({ ok: false, reason: 'wgpu-device-error' });
            return;
          }
          if (token.settled || token.cancelled || stopped) {
            destroyDeviceOnce(device);
            return;
          }
          if (!device) {
            token.settle({ ok: false, reason: 'wgpu-no-device' });
            return;
          }
          token.device = device;
          if (device.limits && !wgpuCheckLimits(device.limits)) {
            token.settle({ ok: false, reason: 'wgpu-device-limits-insufficient' });
            return;
          }
          if (typeof device.addEventListener === 'function') {
            device.addEventListener('uncapturederror', (ev) => {
              const msg = ev && ev.error ? String(ev.error.message || ev.error) : 'uncaptured WebGPU error';
              H.log('invar webgpu uncapturederror: ' + msg);
            });
          }
          const surfFmt = typeof gpu.getPreferredCanvasFormat === 'function'
            ? gpu.getPreferredCanvasFormat()
            : 'bgra8unorm';
          deviceReady = { adapter, device, surfFmt };
          tryCompileCore();
        } catch {
          token.settle({ ok: false, reason: 'wgpu-probe-error' });
        }
      })().catch(() => {
        token.settle({ ok: false, reason: 'wgpu-probe-error' });
      });
    }

    return token;
  }

  function extractPremulBitmapPixels(bmp) {
    try {
      const w = bmp.width | 0, h = bmp.height | 0;
      if (!(w > 0 && h > 0)) return null;
      const c = typeof OffscreenCanvas !== 'undefined'
        ? new OffscreenCanvas(w, h)
        : document.createElement('canvas');
      c.width = w;
      c.height = h;
      const ctx2 = c.getContext('2d');
      if (!ctx2) return null;
      ctx2.drawImage(bmp, 0, 0);
      const idata = ctx2.getImageData(0, 0, w, h);
      const src = idata.data;
      const out = new Uint8Array(w * h * 4);
      for (let i = 0; i < out.length; i += 4) {
        const a = src[i + 3];
        if (a === 255) {
          out[i] = src[i]; out[i + 1] = src[i + 1]; out[i + 2] = src[i + 2]; out[i + 3] = 255;
        } else if (a === 0) {
          out[i] = 0; out[i + 1] = 0; out[i + 2] = 0; out[i + 3] = 0;
        } else {
          out[i] = ((src[i] * a + 127) / 255) | 0;
          out[i + 1] = ((src[i + 1] * a + 127) / 255) | 0;
          out[i + 2] = ((src[i + 2] * a + 127) / 255) | 0;
          out[i + 3] = a;
        }
      }
      return out;
    } catch {
      return null;
    }
  }

  function createWgpuBridge() {
    return {
      AD_MAX,
      AD_PEAK_W,
      ATLAS,
      BLUR_LAYERS,
      FRAME_SNAP_ID_MAX,
      FRAME_SNAP_ID_MIN,
      GLASS_SLOTS,
      H,
      INST,
      LAYER_TEX,
      MB_BLUR_2D_PX,
      MB_BLUR_2D_SG,
      MB_BLUR_7X7_SG,
      MB_WINS,
      MB_X4_SG,
      STREAM_TEX,
      VEIL_MAX,
      VEIL_SETTLE_SEC,
      VEIL_TAU,
      adAdvanceCurMask,
      adCollectAndMatch,
      adFillUniforms,
      adFinalizeFrame,
      adNextDt,
      bandOut,
      bareTextBox,
      blur2dLooks,
      blurDownsamplePlan,
      blurParams,
      boxHits,
      captureKeys,
      closeGlassParts,
      computeDonorPlan,
      customShaders,
      cut,
      damageBounds,
      damageHits,
      damagePinnedSlots,
      destroyDeviceOnce,
      donorEligTids,
      fallbackToWebGL2,
      finishPresent,
      frameBoxes,
      frameIndex,
      freeVideoPicture,
      gadBox,
      ggb,
      glassIdleTick,
      gmap,
      grabLevels,
      grabOf,
      grabSame,
      blurLayerBounds,
      blurBitsShiftEq,
      grabShiftSame,
      grad,
      gshape,
      guvc,
      images,
      inWin,
      invalidateWgpuSurfaces,
      isRedundantClearRect,
      isSimpleRect,
      isWgpuActive,
      applyCurrentWinColorGamut,
      colorGamutRequested: () => colorGamutRequested === 1,
      surfaceGamutP3: () => surfaceGamutP3 === 1,
      layers,
      liquidKindFor,
      mbBands,
      meshExactInt,
      mipCount,
      outsideCut,
      plainBlurBits,
      plainClip,
      progLevelPx,
      rememberCapture,
      resetsGlassBinding,
      rtH,
      rtScale,
      rtW,
      shiftStretched,
      shotAt,
      slotGone,
      slotsForget,
      slotsInvalidate,
      slotsInvalidateLayer,
      streams,
      rideNext,
      rideShown,
      takeParts,
      texSourceOf,
      underSame,
      underShiftSame,
      underTake,
      veilAssign,
      views,
      webglBackend,
      webglGlassLightAngle,
      webglRenderDirty,
      webglRenderScrollShift,
      wins,
      withVideoPictures,
      writeRefFrameDataUrl,
      get activeBackendKind() { return activeBackendKind; }, set activeBackendKind(v) { activeBackendKind = v; },
      get adCurDt() { return adCurDt; }, set adCurDt(v) { adCurDt = v; },
      get adCurMask() { return adCurMask; }, set adCurMask(v) { adCurMask = v; },
      get adFrameSerial() { return adFrameSerial; }, set adFrameSerial(v) { adFrameSerial = v; },
      get adMode() { return adMode; }, set adMode(v) { adMode = v; },
      get adSameAgain() { return adSameAgain; }, set adSameAgain(v) { adSameAgain = v; },
      get adSettling() { return adSettling; }, set adSettling(v) { adSettling = v; },
      get adSlots() { return adSlots; }, set adSlots(v) { adSlots = v; },
      get adStreamsSeen() { return adStreamsSeen; }, set adStreamsSeen(v) { adStreamsSeen = v; },
      get adToldSame() { return adToldSame; }, set adToldSame(v) { adToldSame = v; },
      get atlasPagesN() { return atlasPagesN; }, set atlasPagesN(v) { atlasPagesN = v; },
      get canvas() { return canvas; }, set canvas(v) { canvas = v; },
      get cb() { return cb; }, set cb(v) { cb = v; },
      get contextAnew() { return contextAnew; }, set contextAnew(v) { contextAnew = v; },
      get cssH() { return cssH; }, set cssH(v) { cssH = v; },
      get cssW() { return cssW; }, set cssW(v) { cssW = v; },
      get curH() { return curH; }, set curH(v) { curH = v; },
      get curScale() { return curScale; }, set curScale(v) { curScale = v; },
      get curW() { return curW; }, set curW(v) { curW = v; },
      get cutOn() { return cutOn; }, set cutOn(v) { cutOn = v; },
      get deviceGen() { return deviceGen; }, set deviceGen(v) { deviceGen = v; },
      get dirty() { return dirty; }, set dirty(v) { dirty = v; },
      get dirtyTold() { return dirtyTold; }, set dirtyTold(v) { dirtyTold = v; },
      get dirtyWhole() { return dirtyWhole; }, set dirtyWhole(v) { dirtyWhole = v; },
      get donorOfBuf() { return donorOfBuf; }, set donorOfBuf(v) { donorOfBuf = v; },
      get donorPlanReady() { return donorPlanReady; }, set donorPlanReady(v) { donorPlanReady = v; },
      get dpr() { return dpr; }, set dpr(v) { if (v !== dpr) clearGlyphAhead(); dpr = v; },
      get drewMissing() { return drewMissing; }, set drewMissing(v) { drewMissing = v; },
      get f32() { return f32; }, set f32(v) { f32 = v; },
      get f32Gen() { return f32Gen; }, set f32Gen(v) { f32Gen = v; },
      get fallbackLocked() { return fallbackLocked; }, set fallbackLocked(v) { fallbackLocked = v; },
      get fastRectOn() { return fastRectOn; }, set fastRectOn(v) { fastRectOn = v; },
      get firstFrameSubmitted() { return firstFrameSubmitted; }, set firstFrameSubmitted(v) { firstFrameSubmitted = v; },
      get gadN() { return gadN; }, set gadN(v) { gadN = v; },
      get glassDrawn() { return glassDrawn; }, set glassDrawn(v) { glassDrawn = v; },
      get glassLightAngle() { return glassLightAngle; }, set glassLightAngle(v) { glassLightAngle = v; },
      get glassSlotsClock() { return glassSlotsClock; }, set glassSlotsClock(v) { glassSlotsClock = v; },
      get gn() { return gn; }, set gn(v) { gn = v; },
      get gthrough() { return gthrough; }, set gthrough(v) { gthrough = v; },
      get lastB() { return lastB; }, set lastB(v) { lastB = v; },
      get lastG() { return lastG; }, set lastG(v) { lastG = v; },
      get lastKept() { return lastKept; }, set lastKept(v) { lastKept = v; },
      get lastN() { return lastN; }, set lastN(v) { lastN = v; },
      get lastR() { return lastR; }, set lastR(v) { lastR = v; },
      get missing() { return missing; }, set missing(v) { missing = v; },
      get refFrameName() { return refFrameName; }, set refFrameName(v) { refFrameName = v; },
      get renderBackend() { return renderBackend; }, set renderBackend(v) { renderBackend = v; },
      get rendering() { return rendering; }, set rendering(v) { rendering = v; },
      get shiftCh() { return shiftCh; }, set shiftCh(v) { shiftCh = v; },
      get shiftCw() { return shiftCw; }, set shiftCw(v) { shiftCw = v; },
      get shiftCx() { return shiftCx; }, set shiftCx(v) { shiftCx = v; },
      get shiftCy() { return shiftCy; }, set shiftCy(v) { shiftCy = v; },
      get shiftDxPx() { return shiftDxPx; }, set shiftDxPx(v) { shiftDxPx = v; },
      get shiftDyPx() { return shiftDyPx; }, set shiftDyPx(v) { shiftDyPx = v; },
      get shiftHas() { return shiftHas; }, set shiftHas(v) { shiftHas = v; },
      get stopped() { return stopped; }, set stopped(v) { stopped = v; },
      get streamShows() { return streamShows; }, set streamShows(v) { streamShows = v; },
      get stripsOn() { return stripsOn; }, set stripsOn(v) { stripsOn = v; },
      get underIdx() { return underIdx; }, set underIdx(v) { underIdx = v; },
      get underNowN() { return underNowN; }, set underNowN(v) { underNowN = v; },
      get underPicked() { return underPicked; }, set underPicked(v) { underPicked = v; },
      get underRows() { return underRows; }, set underRows(v) { underRows = v; },
      get underRowsN() { return underRowsN; }, set underRowsN(v) { underRowsN = v; },
      get veil() { return veil; }, set veil(v) { veil = v; },
      get videoPending() { return videoPending; }, set videoPending(v) { videoPending = v; },
      get wgpuFramePipelinesPending() { return wgpuFramePipelinesPending; }, set wgpuFramePipelinesPending(v) { wgpuFramePipelinesPending = v; },
      get wgpuLayerGen() { return wgpuLayerGen; }, set wgpuLayerGen(v) { wgpuLayerGen = v; },
      get wgpuPipelinesPending() { return wgpuPipelinesPending; }, set wgpuPipelinesPending(v) { wgpuPipelinesPending = v; },
      get wgpuState() { return wgpuState; }, set wgpuState(v) { wgpuState = v; },
      get wgpuWin() { return wgpuWin; }, set wgpuWin(v) { wgpuWin = v; },
      get winActive() { return winActive; }, set winActive(v) { winActive = v; },
    };
  }

  function destroyWgpuWin(ww) {
    if (wgpuMod) wgpuMod.destroyWgpuWin(ww);
  }
  function destroyWgpuDevice() {
    if (wgpuMod) {
      wgpuMod.destroyWgpuDevice();
    } else {
      wgpuPipelinesPending = 0;
      wgpuFramePipelinesPending = 0;
    }
  }
  function wgpuUploadRgbaTexture(w, h, px) {
    return wgpuMod ? wgpuMod.wgpuUploadRgbaTexture(w, h, px) : null;
  }
  function wgpuUploadBitmapTexture(bmp) {
    return wgpuMod ? wgpuMod.wgpuUploadBitmapTexture(bmp) : null;
  }
  function wgpuUploadStream(s, video = null) {
    return wgpuMod ? wgpuMod.wgpuUploadStream(s, video) : false;
  }
  function wgpuPutGlyph(x, y, img) {
    return wgpuMod ? wgpuMod.wgpuPutGlyph(x, y, img) : false;
  }
  function wgpuAtlasPut(x, y, w, h, rgba) {
    return wgpuMod ? wgpuMod.wgpuAtlasPut(x, y, w, h, rgba) : false;
  }
  function wgpuAtlasResizePages(n) {
    return wgpuMod ? wgpuMod.wgpuAtlasResizePages(n) : false;
  }
  function wgpuLayerRender(id, physW, physH, scale, f64, count) {
    return wgpuMod ? wgpuMod.wgpuLayerRender(id, physW, physH, scale, f64, count) : 0;
  }
  function wgpuLayerReadRgbaAsync(id) {
    return wgpuMod ? wgpuMod.wgpuLayerReadRgbaAsync(id) : Promise.resolve(null);
  }
  function wgpuSetupPopupWindow(s) {
    return wgpuMod ? wgpuMod.wgpuSetupPopupWindow(s) : false;
  }

  function replaceCanvasNode(oldCanvas, targetDoc) {
    const d = targetDoc || doc || document;
    const next = d.createElement('canvas');
    if (oldCanvas) {
      if (oldCanvas.id) next.id = oldCanvas.id;
      if (oldCanvas.className) next.className = oldCanvas.className;
      if (oldCanvas.style && next.style) next.style.cssText = oldCanvas.style.cssText || '';
      if (oldCanvas.attributes) {
        for (const a of [...oldCanvas.attributes]) {
          if (a && a.name && a.name !== 'style' && a.name !== 'id' && a.name !== 'class') {
            next.setAttribute(a.name, a.value);
          }
        }
      }
      next.width = oldCanvas.width;
      next.height = oldCanvas.height;
      if (oldCanvas.parentNode && typeof oldCanvas.parentNode.replaceChild === 'function') {
        oldCanvas.parentNode.replaceChild(next, oldCanvas);
      } else if (oldCanvas.parentNode && typeof oldCanvas.parentNode.insertBefore === 'function') {
        oldCanvas.parentNode.insertBefore(next, oldCanvas);
        if (typeof oldCanvas.remove === 'function') oldCanvas.remove();
      }
    }
    return next;
  }

  function freezeAllWindowAsync() {
    if (pendingRaf) { cancelPageFrame(pendingRaf); pendingRaf = 0; }
    pending = false;
    cancelPrewarm();
    cancelShaderWait();
    if (adRaf) { try { cancelAnimationFrame(adRaf); } catch {} adRaf = 0; }
    for (let i = 1; i < MB_WINS; i++) {
      const s = wins[i];
      if (!s || s.closed) continue;
      try { if (s.raf) s.win.cancelAnimationFrame(s.raf); } catch {}
      s.raf = 0;
      s.pending = false;
      clearPrewarmTimer(s.prewarmTimer, s.prewarmIsIdle);
      cancelShaderWaitSlot(s.shaderWaitRaf, s.win);
      if (s.adRaf) { try { s.win.cancelAnimationFrame(s.adRaf); } catch {} s.adRaf = 0; }
    }
  }

  function cancelWindowPointers(targetCanvas, targetDoc, deferCallbacks = false, targetWid = winActive) {
    if (targetDoc && targetDoc.pointerLockElement === targetCanvas && typeof targetDoc.exitPointerLock === 'function') {
      try { targetDoc.exitPointerLock(); } catch {}
    }
    if (activePointers && activePointers.size > 0) {
      const entries = [...activePointers.entries()];
      activePointers.clear();
      fingers.clear();
      const pendingCalls = [];
      for (const [pid, info] of entries) {
        if (info && info.el && typeof info.el.releasePointerCapture === 'function') {
          try { info.el.releasePointerCapture(pid); } catch {}
        }
        if (info && info.isTouch) pendingCalls.push([13, pid]);
        else pendingCalls.push([3, 0]);
      }
      if (pendingCalls.length > 0 && cb && typeof cb.pointer === 'function') {
        const origSlot = targetWid > 0 ? wins[targetWid] : null;
        const dispatch = () => {
          if (stopped || !cb || typeof cb.pointer !== 'function') return;
          for (let i = 0; i < pendingCalls.length; i++) {
            if (stopped || !cb || typeof cb.pointer !== 'function') break;
            if (targetWid > 0 && (wins[targetWid] !== origSlot || !origSlot || origSlot.closed || origSlot.closing)) break;
            const [kind, pid] = pendingCalls[i];
            try { cb.pointer(kind, 0, 0, pid); } catch {}
          }
        };
        if (deferCallbacks) {
          queueMicrotask(() => {
            if (stopped) return;
            if (targetWid > 0 && (wins[targetWid] !== origSlot || !origSlot || origSlot.closed || origSlot.closing)) return;
            inWin(targetWid, dispatch);
          });
        } else {
          dispatch();
        }
      }
    }
  }

  function uploadPremulRgbaToGl(g, w, h, px) {
    if (!g || (g.isContextLost && g.isContextLost()) || !(w > 0 && h > 0) || !px || px.byteLength < w * h * 4) return null;
    glDrainError(g);
    const tex = g.createTexture();
    if (!tex) return null;
    g.bindTexture(g.TEXTURE_2D, tex);
    g.pixelStorei(g.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
    g.pixelStorei(g.UNPACK_ALIGNMENT, 4);
    g.texImage2D(g.TEXTURE_2D, 0, g.RGBA, w, h, 0, g.RGBA, g.UNSIGNED_BYTE, px);
    g.texParameteri(g.TEXTURE_2D, g.TEXTURE_MIN_FILTER, g.LINEAR_MIPMAP_LINEAR);
    g.texParameteri(g.TEXTURE_2D, g.TEXTURE_MAG_FILTER, g.LINEAR);
    g.texParameteri(g.TEXTURE_2D, g.TEXTURE_WRAP_S, g.CLAMP_TO_EDGE);
    g.texParameteri(g.TEXTURE_2D, g.TEXTURE_WRAP_T, g.CLAMP_TO_EDGE);
    g.generateMipmap(g.TEXTURE_2D);
    if ((g.isContextLost && g.isContextLost()) || glHasError(g)) {
      g.deleteTexture(tex);
      return null;
    }
    return tex;
  }

  function fallbackToWebGL2(reason, replaceCanvas, deferOutside = false) {
    if (fallbackLocked || stopped) return false;
    const wasRuntimeActive = activeBackendKind === 'webgpu';
    const shouldDeferOutside = !!(deferOutside || inFrame);
    fallbackLocked = true;
    deviceGen++;
    cancelWgpuPreprobe();
    clearLayerReadReqs(true, shouldDeferOutside);
    freezeAllWindowAsync();
    destroyWgpuDevice();

    const oldCanvas = canvas;
    if (replaceCanvas && oldCanvas) {
      cancelWindowPointers(oldCanvas, doc, shouldDeferOutside, 0);
      if (canvasAbort) { try { canvasAbort.abort(); } catch {} canvasAbort = null; }
      if (sizeObserver) { try { sizeObserver.disconnect(); } catch {} sizeObserver = null; }
      canvas = replaceCanvasNode(oldCanvas, doc);
      if (wins[0]) wins[0].canvas = canvas;
    }

    canvasContextAcquired = false;
    canvasConfigured = false;
    renderBackend = webglBackend;

    if (wasRuntimeActive) {
      // Reset atlas page count BEFORE setupGL() so GL allocates a fresh 1-page atlas.
      atlasPagesN = 1;
      atlasUsed = [[0, 0]];
    }

    try {
      setupGL();
    } catch (e) {
      gl = null;
      activeBackendKind = 'none';
      backendFallbackReason = reason + '+webgl2-failed';
      markBackendReady('none', backendFallbackReason);
      H.stop();
      dispatchHostEvent('invar:fatal', { backend: 'none', reason: backendFallbackReason, error: e });
      return false;
    }

    // Set activeBackendKind IMMEDIATELY after setupGL succeeds so uploadStream, decodeImage,
    // popup rebuilds, and OUTSIDE_GPU_RESET observers all see the live WebGL2 backend.
    activeBackendKind = 'webgl2';
    backendFallbackReason = reason;
    markBackendReady('webgl2', reason);
    applyCurrentWinColorGamut();

    // (one handed over since its input was bound is where a lost context is heard of now)
    if ((replaceCanvas || surfaces.get(canvas) !== canvas) && typeof rebindCanvasEl === 'function') {
      rebindCanvasEl(canvas);
    }

    if (wasRuntimeActive) {
      glassLost();
      layers.clear();
      for (const sh of customShaders.values()) { sh.prog = null; sh.wgpu = null; }
      shaderVao = null;
      shaderF16Ok = null;
      meshProg = null;
      meshVao = null;
      meshVbo = null;
      meshIbo = null;
      meshLoc = null;
      uploadedFor = -1;
      textChanged();
      for (const s of streams.values()) {
        s.tex = null;
        s.wgpuTex = null;
        s.wgpuView = null;
        uploadStream(s);
      }
      const devMax = glMaxTex(gl);
      for (const [id, im] of images) {
        if (im.state !== 1 && !im.lostRecoverable && !(im.state === 0 && (im.bytes || im.blob || im.pdf))) continue;
        // Synchronously upload already-ready WebGPU images from their exact premultiplied CPU pixels
        // (covers RAW, PNG/JPEG/SVG bitmaps, and rendered PDF pages with zero async re-decode flicker).
        if (im.state === 1 && im.cpuPixels && im.w > 0 && im.h > 0 && im.w <= devMax && im.h <= devMax &&
            im.cpuPixels.byteLength >= im.w * im.h * 4) {
          const tex = uploadPremulRgbaToGl(gl, im.w, im.h, im.cpuPixels);
          if (tex) {
            if (im.cpuPixelsOwned) {
              cpuImagePixelsBytes = Math.max(0, cpuImagePixelsBytes - im.cpuPixels.byteLength);
            }
            Object.assign(im, {
              state: 1, tex, wgpuTex: null, wgpuView: null, cpuPixels: null, cpuPixelsOwned: false,
              mips: mipCount(im.w, im.h), gamutP3: 0, lostRecoverable: false,
            });
            continue;
          }
        }
        im.gen = (im.gen || 0) + 1;
        if (im.cpuPixelsOwned && im.cpuPixels) {
          cpuImagePixelsBytes = Math.max(0, cpuImagePixelsBytes - im.cpuPixels.byteLength);
        }
        Object.assign(im, { state: 0, tex: null, wgpuTex: null, wgpuView: null, cpuPixels: null, cpuPixelsOwned: false, lostRecoverable: false });
        told.delete(OUTSIDE_IMAGE + ':' + id);
        if (im.pdf) enqueuePdfPage(id, im);
        else decodeImage(id, im.bytes || im.blob, im.maxPx);
      }
      // Rebuild all open popups onto WebGL2 with fresh canvases.
      for (let i = 1; i < MB_WINS; i++) {
        const s = wins[i];
        if (!s || s.closed || s.closing) continue;
        let rebuilt = false;
        inWin(i, () => {
          try {
            cancelWindowPointers(canvas, doc, shouldDeferOutside, i);
            if (canvasAbort) { try { canvasAbort.abort(); } catch {} canvasAbort = null; }
            if (sizeObserver) { try { sizeObserver.disconnect(); } catch {} sizeObserver = null; }
            canvas = replaceCanvasNode(canvas, doc);
            s.canvas = canvas;
            setupGL();
            glassLost();
            uploadedFor = -1;
            s.texs.clear();
            slotAtlas();
            if (typeof rebindCanvasEl === 'function') rebindCanvasEl(canvas);
            rebuilt = true;
          } catch (err) {
            H.log('invar popup fallback rebuild failed (' + i + '): ' + err);
          }
        });
        if (!rebuilt) {
          slotGone(s, true);
          try { s.win.close(); } catch {}
        }
      }
      contextAnew = true;
      if (outside) {
        if (shouldDeferOutside) {
          queueMicrotask(() => { if (!stopped && outside) outside(OUTSIDE_GPU_RESET, 1, 0); });
        } else {
          outside(OUTSIDE_GPU_RESET, 0, 0);
        }
      }
    } else {
      // Flush any streams that decoded while pending.
      for (const s of streams.values()) {
        if (s.shown && !s.tex) uploadStream(s);
      }
    }

    dispatchHostEvent('invar:backend', { backend: 'webgl2', fallbackReason: reason, gen: deviceGen });
    dirtyWhole = true;
    cvOk = false;
    H.requestFrame();
    return true;
  }

  function failGraphicsStartup(reason, err) {
    gl = null;
    activeBackendKind = 'none';
    backendFallbackReason = reason;
    markBackendReady('none', backendFallbackReason);
    H.stop();
    dispatchHostEvent('invar:fatal', { backend: 'none', reason: backendFallbackReason, error: err });
  }

  let activeInitPromise = null;
  function initGraphicsBackendAsync({ warmPipelines = false } = {}) {
    if (stopped) return Promise.resolve({ backend: 'none', fallbackReason: 'stopped' });
    if (activeInitPromise) {
      if (!warmPipelines) return activeInitPromise;
      return activeInitPromise.then(async (res) => {
        if (stopped) return { backend: 'none', fallbackReason: 'stopped' };
        if (activeBackendKind === 'webgpu' && wgpuState && wgpuState.backend) {
          await wgpuState.backend.warmCorePipelines({ requireKind0: true });
          if (stopped) return { backend: 'none', fallbackReason: 'stopped' };
          return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
        }
        return res;
      });
    }
    if (activeBackendKind !== 'pending') {
      if (warmPipelines && activeBackendKind === 'webgpu' && wgpuState && wgpuState.backend) {
        return wgpuState.backend.warmCorePipelines({ requireKind0: true }).then(() => (
          stopped
            ? { backend: 'none', fallbackReason: 'stopped' }
            : { backend: activeBackendKind, fallbackReason: backendFallbackReason }
        ));
      }
      return Promise.resolve({ backend: activeBackendKind, fallbackReason: backendFallbackReason });
    }
    const p = (async () => {
      const myGen = ++deviceGen;
      const req = requestedBackend();
      if (req === 'webgpu' && !fallbackLocked) {
        const autoReason = autoFallbackReason();
        if (autoReason) {
          fallbackLocked = true;
          backendFallbackReason = autoReason;
        }
      }
      if (req !== 'webgpu' || fallbackLocked) {
        cancelWgpuPreprobe();
        if (activeBackendKind === 'pending') {
          try {
            setupGL();
          } catch (e) {
            const reason = backendFallbackReason
              ? (backendFallbackReason + '+webgl2-failed')
              : 'webgl2-failed';
            failGraphicsStartup(reason, e);
            throw e;
          }
          markBackendReady('webgl2', backendFallbackReason);
          if (backendFallbackReason) {
            dispatchHostEvent('invar:backend', { backend: 'webgl2', fallbackReason: backendFallbackReason, gen: deviceGen });
          }
        }
        return stopped
          ? { backend: 'none', fallbackReason: 'stopped' }
          : { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }
      const gpu = safeNavigatorGpu();
      if (!gpu) {
        const ok = fallbackToWebGL2('wgpu-unsupported', false);
        if (!ok) throw new Error('Neither WebGPU nor WebGL2 is available.');
        return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }
      const token = wgpuPreprobe || startWgpuPreprobe();
      const probe = token ? await token.promise : { ok: false, reason: 'wgpu-unsupported' };
      if (stopped) {
        if (probe && probe.device) destroyDeviceOnce(probe.device);
        return { backend: 'none', fallbackReason: 'stopped' };
      }
      if (fallbackLocked || deviceGen !== myGen) {
        if (probe && probe.device) destroyDeviceOnce(probe.device);
        return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }
      if (!probe || !probe.ok || !wgpuMod) {
        if (probe && probe.device) destroyDeviceOnce(probe.device);
        const ok = fallbackToWebGL2((probe && probe.reason) || 'wgpu-probe-failed', false);
        if (!ok) throw new Error('Neither WebGPU nor WebGL2 is available.');
        return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }

      const { device, surfFmt } = probe;
      let ctx = null;
      try {
        ctx = surfaceOf(canvas).getContext('webgpu');
      } catch {
        ctx = null;
      }
      if (!ctx) {
        destroyDeviceOnce(device);
        const ok = fallbackToWebGL2('wgpu-no-context', false);
        if (!ok) throw new Error('Neither WebGPU nor WebGL2 is available.');
        return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }
      canvasContextAcquired = true;

      let scopeError = null;
      let lostReason = null;
      const hasScopes = typeof device.pushErrorScope === 'function' && typeof device.popErrorScope === 'function';
      let scopesPushed = false;
      const lostRace = device.lost && typeof device.lost.then === 'function'
        ? device.lost.then((info) => ({ lost: true, info }))
        : new Promise(() => {});

      try {
        if (hasScopes) {
          device.pushErrorScope('validation');
          device.pushErrorScope('out-of-memory');
          device.pushErrorScope('internal');
          scopesPushed = true;
        }
        ctx.configure({
          device,
          format: surfFmt,
          alphaMode: 'premultiplied',
          usage: WGPU_TEX_RENDER,
        });
        canvasConfigured = true;
        const probeEnc = device.createCommandEncoder();
        device.queue.submit([probeEnc.finish()]);
        if (scopesPushed) {
          scopesPushed = false;
          let myCancel = null;
          const cancelRace = new Promise((resolve) => { myCancel = resolve; activeInitCancel = resolve; });
          const rawScopeTo = Number(H.env('INVAR_WEBGPU_TIMEOUT_MS'));
          const scopeTimeoutMs = Number.isFinite(rawScopeTo) && rawScopeTo > 0 ? rawScopeTo : 3000;
          let scopeTimer = 0;
          const timeoutRace = new Promise((resolve) => {
            scopeTimer = setTimeout(() => { scopeTimer = 0; resolve({ timedOut: true }); }, scopeTimeoutMs);
          });
          const scopeAll = Promise.all([device.popErrorScope(), device.popErrorScope(), device.popErrorScope()]);
          scopeAll.catch(() => {});
          try {
            const res = await Promise.race([
              scopeAll.then((errs) => ({ errs })),
              lostRace,
              cancelRace,
              timeoutRace,
            ]);
            if (res && res.cancelled) {
              // Cancelled by H.stop / H.renderInit / fallbackToWebGL2: handled by post-await guards below.
            } else if (res && res.timedOut) {
              scopeError = 'wgpu-init-scope-timeout';
            } else if (res && res.lost) {
              lostReason = 'wgpu-lost-before-frame:' + ((res.info && res.info.reason) || 'unknown');
            } else if (res && res.errs) {
              const hit = res.errs.find(Boolean);
              if (hit) scopeError = 'wgpu-init-scope-error:' + (hit.message || String(hit));
            }
          } finally {
            if (scopeTimer) { clearTimeout(scopeTimer); scopeTimer = 0; }
            if (activeInitCancel === myCancel) activeInitCancel = null;
          }
        }
      } catch (e) {
        if (scopesPushed) {
          scopesPushed = false;
          Promise.all([device.popErrorScope(), device.popErrorScope(), device.popErrorScope()]).catch(() => {});
        }
        scopeError = 'wgpu-configure-error';
      }

      if (stopped) {
        destroyDeviceOnce(device);
        return { backend: 'none', fallbackReason: 'stopped' };
      }
      if (fallbackLocked || deviceGen !== myGen) {
        destroyDeviceOnce(device);
        return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }
      if (scopeError || lostReason) {
        destroyDeviceOnce(device);
        const ok = fallbackToWebGL2(scopeError || lostReason, true);
        if (!ok) throw new Error('Neither WebGPU nor WebGL2 is available.');
        return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }

      const gen = myGen;
      let backend = null;
      try {
        atlasLayersMost = Math.min(256, (device.limits && device.limits.maxTextureArrayLayers) | 0 || 256);
        backend = wgpuMod.createWebGPUBackend(probe);
      } catch (e) {
        destroyDeviceOnce(device);
        const ok = fallbackToWebGL2('wgpu-setup-error', true);
        if (!ok) throw new Error('Neither WebGPU nor WebGL2 is available.');
        return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
      }
      wgpuState = backend.state;
      if (token && token.device === device) token.device = null;
      wgpuWin = { ctx, cv: null, cv2: null, cvOk: false, swapOk: false, swapW: 0, swapH: 0, validatedW: 0, validatedH: 0, firstValidated: false, blPyCache: null };
      if (wins[0]) wins[0].wgpuWin = wgpuWin;
      renderBackend = backend;
      wgpuGamutApplied = false;
      surfaceGamutP3 = 0;

      if (device.lost && typeof device.lost.then === 'function') {
        device.lost.then((info) => {
          if (stopped || device.__invarDestroyed || (info && info.reason === 'destroyed')) return;
          if (deviceGen !== gen || activeBackendKind !== 'webgpu') return;
          inWin(0, () => fallbackToWebGL2('wgpu-device-lost:' + ((info && info.reason) || 'unknown'), true));
        }).catch(() => {});
      }

      markBackendReady('webgpu', null);
      applyCurrentWinColorGamut();
      dispatchHostEvent('invar:backend', { backend: 'webgpu', fallbackReason: null, gen: deviceGen });
      for (const s of streams.values()) {
        if (s.shown && !s.wgpuTex) uploadStream(s);
      }
      if (warmPipelines) {
        await backend.warmCorePipelines({ requireKind0: true });
      } else {
        backend.warmCorePipelines({ requireKind0: false, minimal: true }).catch(() => {});
      }
      if (stopped) return { backend: 'none', fallbackReason: 'stopped' };
      return { backend: activeBackendKind, fallbackReason: backendFallbackReason };
    })();
    activeInitPromise = p;
    const clearInit = () => { if (activeInitPromise === p) activeInitPromise = null; };
    p.then(clearInit, clearInit);
    return p;
  }

  H.run = (title, frame, pointer, wheel, key, text) => {
    document.title = title;
    canvas = document.getElementById('c');
    if (viewLayer && canvas && canvas.style) canvas.style.zIndex = '1';
    ta = document.getElementById('ime');
    if (ta && ta.style) {
      ta.style.whiteSpace = 'pre';
      ta.style.overflowWrap = 'normal';
      ta.style.pointerEvents = 'none';
      ta.style.tabSize = '8';
    }
    pw = makePasswordInput(document, ta);
    reportBootStage('graphics');
    const req = requestedBackend();
    let wantWgpu = req === 'webgpu' && !fallbackLocked;
    let syncFallbackReason = null;
    if (wantWgpu) {
      const autoReason = autoFallbackReason();
      if (autoReason) {
        // Mobile/tablet and Safari/WebKit desktop auto-fallback synchronously to WebGL2 without probing
        // navigator.gpu or loading host_webgpu.js, unless ?INVAR_WEB_BACKEND=webgpu is explicitly requested.
        fallbackLocked = true;
        backendFallbackReason = autoReason;
        wantWgpu = false;
        syncFallbackReason = autoReason;
      } else {
        const gpu = safeNavigatorGpu();
        if (!gpu) {
          // WebGPU requested without navigator.gpu: take synchronous WebGL2 fast path, preserving microtask order.
          fallbackLocked = true;
          backendFallbackReason = 'wgpu-unsupported';
          wantWgpu = false;
          syncFallbackReason = 'wgpu-unsupported';
        }
      }
    }
    let gpuInitPromise = null;
    if (!wantWgpu) {
      cancelWgpuPreprobe();
      // (no WebGL2 either: the page told, ready settled as 'none', the host stopped, nothing more set up)
      try {
        setupGL();
      } catch (e) {
        failGraphicsStartup(syncFallbackReason ? (syncFallbackReason + '+webgl2-failed') : 'webgl2-failed', e);
        return;
      }
      markBackendReady(renderBackend.kind, backendFallbackReason);
      if (backendFallbackReason) {
        dispatchHostEvent('invar:backend', { backend: 'webgl2', fallbackReason: backendFallbackReason, gen: deviceGen });
      }
      for (const s of streams.values()) {
        if (s.shown && !s.tex) uploadStream(s);
      }
    }
    setupInput();
    if (views.size) placeSitePresses();
    setupPage();
    // (the page's window, 0: what it keeps is put here as another's frame or input is handled, winUse)
    wins[0] = { wid: 0, win: window, closed: false, closing: false, wake: wakes0, texs: new Map(), under: null,
      coverBoxes: [], takePresses: null, wgpuWin: null, canvasAbort, rebindCanvasEl, activePointers };
    // the windows opened beside the page go with it
    window.addEventListener('pagehide', () => {
      for (let i = 1; i < MB_WINS; i++) {
        const s = wins[i];
        if (s && !s.closed) { slotGone(s, false); try { s.win.close(); } catch (e) { /* gone already */ } }
      }
    });
    // Remember what every key told the app, including one received with a modifier already held.
    modifiersSaid = 0;
    cb = { frame, pointer, wheel, key: (code, mods) => { modifiersSaid = mods; key(code, mods); }, text };
    window.__mb = cb;
    resize();
    reportBootStage('firstFrame');
    if (!wantWgpu) {
      // Synchronous WebGL2 fast path: preserve exact original microtask ordering.
      h264Asked.then(() => {
        if (stopped || activeBackendKind === 'none') return;
        known = true;
        H.requestFrame();
      });
    } else {
      gpuInitPromise = initGraphicsBackendAsync({ warmPipelines: false }).catch((err) => {
        H.log('invar graphics init fatal: ' + err);
        return { backend: 'none', fallbackReason: 'fatal' };
      });
      Promise.all([h264Asked, gpuInitPromise]).then(() => {
        if (stopped || activeBackendKind === 'none' || activeBackendKind === 'pending') return;
        known = true;
        H.requestFrame();
      });
    }
  };

  // ---- windows (@hostapi.windows_in_process, window_open_id …; host_web.pion's windows) ----
  // A window of the run beside the page is a popup of the same origin, opened by the page itself (window.open of
  // about:blank), so it is the same program, core and memory as the page: its own canvas, WebGL 2 context, textarea and
  // input, drawn and handled as the page is, each frame and event of it handed to the app with it in place (winUse:
  // the globals of the drawing and the input above are that window's while it is, the page's put back after;
  // H.windows(4) says which, as ui's window_slots.pion in_host_window reads it). A WebGL texture is its context's alone:
  // the glyph atlas, the run's, is put in every window's texture of it as a glyph is drawn (H.glyphPut), and a window
  // opened later copies as much of the page's as is filled; a picture decoded or a stream's frame shown is the page's
  // texture, copied into a window's own as that window first draws it (slotTex). A window the person closes (its
  // pagehide) is let go of and the app told (outside OUTSIDE_WINDOW, -1), between its events; one the app closes
  // (H.windows(3)) is not told again. Its id is not given to another till that is told.
  // Ops: 0 whether windows open here (1, or 0: a run to a declared moment, one rendering, a page that cannot open one),
  // 1 open one (`what`: JSON {role, title, w, h, minW, minH}, each optional; its id, 0 if none opened), 2 bring `wid` to
  // the front (1, 0 gone), 3 close `wid`, 4 the window handled now, 5 set `wid`'s title (-1: the window handled now),
  // 8 what window `wid` is now (8 | 1 shown | 2 with the focus; 0 none such).
  const OUTSIDE_WINDOW = 17;
  // (where a window of a role was as it last closed, in this run: the next of that role opens there)
  const rolesKept = new Map();
  function winSave(s) {
    Object.assign(s, {
      canvas, gl, vs, vsAd, prog, progs, progFlat, ufVp, progRect, urVp, urScale, urTop, urBlur, progGen, progNow, postProgs, adProg, adPeakProg, vao, quadBuf, instTex, instTexRows, blCompTex, glBound, maxTex2d, atlasTex, standTex, ta, pw, U, ADU, ADPU,
      extParallel, pvs, progsAll, glGen, prewarmQueued, prewarmTimer, prewarmIsIdle, prewarmInFlight, prewarmPlan, prewarmPolls, prewarmNeedIdle, prewarmTarget, shaderWaitRaf, shaderWaitStart, shaderWaitReadyCount, shaderWaitHidden, shaderDeferred, presentedOnce, lastPresentAt, startNeededGen, startNeededScale, startNeededPending, pendingFences, pendingProgs, pendingFlat, pendingRect, pendingPostProgs, pendingAd, pendingAdPeak,
      cssW, cssH, dpr, curW, curH, curScale, rectLeft, rectTop, rectValid, sizeDirty, sizeObserver,
      lv, lvW, lvH, bdTex, lensLv, lensW, lensH, lensOx, lensOy, lensVpW, lensVpH, lensPh, blTex, blFb, blW, blH, blPy, blPyW, blPyH, blPyCache, glassSlots, glassSlotsClock, glassFrameSeq, adTex, adFb, adPeakTex, adPeakFb, adCur, adSlots, veil, adLastTime, adFrameSerial, adSettling, adRaf, adStreamsSeen, adSameAgain, lastN, lastR, lastG, lastB, lastKept, f32,
      cv, cv2, cvOk, ufVpW, ufVpH, target, dirty, dirtyWhole, dirtyTold, shiftHas, shiftCx, shiftCy, shiftCw, shiftCh, shiftDxPx, shiftDyPx, missing, drewMissing, cutOn, glassLightAngle,
      uploadedFor, imeActive, composing, compHasData, imeX, imeY, imeH, imePendingPos, taHad, imeKind, viewLayer,
      under, coverBoxes, takePresses, doc, hostWin, glassIdle, wgpuWin, canvasAbort, rebindCanvasEl, activePointers, surfaceGamutP3, glGamutApplied, wgpuGamutApplied,
    });
  }
  function winLoad(s) {
    ({
      canvas, gl, vs, vsAd, prog, progs, progFlat, ufVp, progRect, urVp, urScale, urTop, urBlur, progGen, progNow, postProgs, adProg, adPeakProg, vao, quadBuf, instTex, instTexRows, blCompTex, glBound, maxTex2d, atlasTex, standTex, ta, pw, U, ADU, ADPU,
      extParallel, pvs, progsAll, glGen, prewarmQueued, prewarmTimer, prewarmIsIdle, prewarmInFlight, prewarmPlan, prewarmPolls, prewarmNeedIdle, prewarmTarget, shaderWaitRaf, shaderWaitStart, shaderWaitReadyCount, shaderWaitHidden, shaderDeferred, presentedOnce, lastPresentAt, startNeededGen, startNeededScale, startNeededPending, pendingFences, pendingProgs, pendingFlat, pendingRect, pendingPostProgs, pendingAd, pendingAdPeak,
      cssW, cssH, dpr, curW, curH, curScale, rectLeft, rectTop, rectValid, sizeDirty, sizeObserver,
      lv, lvW, lvH, bdTex, lensLv, lensW, lensH, lensOx, lensOy, lensVpW, lensVpH, lensPh, blTex, blFb, blW, blH, blPy, blPyW, blPyH, blPyCache, glassSlots, glassSlotsClock, glassFrameSeq, adTex, adFb, adPeakTex, adPeakFb, adCur, adSlots, veil, adLastTime, adFrameSerial, adSettling, adRaf, adStreamsSeen, adSameAgain, lastN, lastR, lastG, lastB, lastKept, f32,
      cv, cv2, cvOk, ufVpW, ufVpH, target, dirty, dirtyWhole, dirtyTold, shiftHas, shiftCx, shiftCy, shiftCw, shiftCh, shiftDxPx, shiftDyPx, missing, drewMissing, cutOn, glassLightAngle,
      uploadedFor, imeActive, composing, compHasData, imeX, imeY, imeH, imePendingPos, taHad, imeKind, viewLayer,
      under, coverBoxes, takePresses, doc, hostWin, glassIdle, wgpuWin, canvasAbort, rebindCanvasEl, activePointers, surfaceGamutP3, glGamutApplied, wgpuGamutApplied,
    } = s);
  }
  // window `wid` put in place; false where it is gone (nothing of it is handled)
  function winUse(wid) {
    if (wid === winActive) return true;
    const to = wins[wid], from = wins[winActive];
    if (!to || !from || (wid !== 0 && to.closed)) return false;
    winSave(from);
    winLoad(to);
    winActive = wid;
    return true;
  }
  // `f` done as window `wid`, the one in place before put back after
  function inWin(wid, f) {
    if (wid === winActive) return f();
    const back = winActive;
    if (!winUse(wid)) return undefined;
    try { return f(); } finally { winUse(back); }
  }
  const mainGl = () => (winActive === 0 || !wins[0] ? gl : wins[0].gl);
  const liveSlot = (wid) => {
    const s = wid > 0 && wid < MB_WINS ? wins[wid] : null;
    return s && !s.closed && !s.closing ? s : null;
  };
  const windowsHere = () => shotAt < 0 && !globalThis.__mbrender && typeof window !== 'undefined' &&
    typeof window.open === 'function';

  // A texture of `g`'s read back (premultiplied RGBA, its first row first), or null; of an array's, its page `layer`.
  function texPixels(g, tex, w, h, layer) {
    if (!g || !tex || w <= 0 || h <= 0 || g.isContextLost()) return null;
    const was = g.getParameter(g.FRAMEBUFFER_BINDING);
    const fb = g.createFramebuffer();
    g.bindFramebuffer(g.FRAMEBUFFER, fb);
    if (layer === undefined) g.framebufferTexture2D(g.FRAMEBUFFER, g.COLOR_ATTACHMENT0, g.TEXTURE_2D, tex, 0);
    else g.framebufferTextureLayer(g.FRAMEBUFFER, g.COLOR_ATTACHMENT0, tex, 0, layer);
    let px = null;
    if (g.checkFramebufferStatus(g.FRAMEBUFFER) === g.FRAMEBUFFER_COMPLETE) {
      px = new Uint8Array(w * h * 4);
      g.readPixels(0, 0, w, h, g.RGBA, g.UNSIGNED_BYTE, px);
    }
    g.bindFramebuffer(g.FRAMEBUFFER, was);
    g.deleteFramebuffer(fb);
    return px;
  }
  function newTex() {
    const t = gl.createTexture();
    if (!t) return null;
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    return t;
  }
  // The texture of picture or stream `tid` (`im`: images' or streams' entry, its page's texture ready) in window `s`,
  // in place now: made of the page's as it first draws it, a stream's again at each frame shown since. (On texture
  // unit 1, which drawFrame binds it to next: the others hold the atlas, the capture and the shapes' pieces.)
  function slotTex(s, tid, im) {
    if (!s || !gl) return null;
    let e = s.texs.get(tid);
    if (tid > STREAM_TEX && tid <= LAYER_TEX) {
      if (!im.shown) return null;
      const gen = im.shownGen || 0;
      if (e && e.gen === gen) return e.tex;
      if (gl.isContextLost && gl.isContextLost()) return null;
      gl.activeTexture(gl.TEXTURE1);
      if (!e) {
        const t = newTex();
        if (!t) return null;
        e = { tex: t, gen: -1 };
        s.texs.set(tid, e);
      }
      gl.bindTexture(gl.TEXTURE_2D, e.tex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, im.shown);
      e.gen = gen;
      e.gamutP3 = (gl.unpackColorSpace === 'display-p3') ? 1 : 0;
      return e.tex;
    }
    if (e) return e.tex || null;
    if (gl.isContextLost && gl.isContextLost()) return null;
    const srcGamutP3 = tid <= STREAM_TEX ? (im.gamutP3 ? 1 : 0) : im.gamutP3;
    const px = texPixels(wins[0].gl, im.tex, im.w, im.h);
    if (!px) return null;
    const sMax = glMaxTex(gl);
    let upW = im.w, upH = im.h, upPx = px;
    if (upW > sMax || upH > sMax) {
      const k = sMax / Math.max(upW, upH);
      upW = Math.max(1, Math.min(sMax, Math.round(im.w * k)));
      upH = Math.max(1, Math.min(sMax, Math.round(im.h * k)));
      const targetGl = gl;
      const srcTex = im.tex;
      const myEntry = { tex: null, pending: true, gen: (s.texGen = (s.texGen || 0) + 1), gamutP3: srcGamutP3 };
      s.texs.set(tid, myEntry);
      const isAlive = () => !s.closed && s.texs.get(tid) === myEntry && texSourceOf(tid) === im && im.tex === srcTex;
      downscaleRawPremulAsync(px, im.w, im.h, upW, upH, isAlive).then((scaled) => {
        if (!scaled || !isAlive()) {
          if (s.texs.get(tid) === myEntry) s.texs.delete(tid);
          return;
        }
        const g = s.gl || targetGl;
        if (!g || (g.isContextLost && g.isContextLost())) {
          if (s.texs.get(tid) === myEntry) s.texs.delete(tid);
          return;
        }
        try {
          g.activeTexture(g.TEXTURE1);
          glDrainError(g);
          const t = g.createTexture();
          if (!t) {
            if (s.texs.get(tid) === myEntry) s.texs.delete(tid);
            return;
          }
          g.bindTexture(g.TEXTURE_2D, t);
          g.pixelStorei(g.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
          g.pixelStorei(g.UNPACK_ALIGNMENT, 4);
          g.texImage2D(g.TEXTURE_2D, 0, g.RGBA, upW, upH, 0, g.RGBA, g.UNSIGNED_BYTE, scaled);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_MIN_FILTER, g.LINEAR_MIPMAP_LINEAR);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_MAG_FILTER, g.LINEAR);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_WRAP_S, g.CLAMP_TO_EDGE);
          g.texParameteri(g.TEXTURE_2D, g.TEXTURE_WRAP_T, g.CLAMP_TO_EDGE);
          g.generateMipmap(g.TEXTURE_2D);
          if (glHasError(g) || (g.isContextLost && g.isContextLost())) {
            g.deleteTexture(t);
            if (s.texs.get(tid) === myEntry) s.texs.delete(tid);
            return;
          }
          myEntry.tex = t;
          myEntry.pending = false;
          s.cvOk = false;
          if (s.glassSlots) {
            const target = Math.fround(tid);
            for (let i = 0; i < GLASS_SLOTS; i++) {
              if (slotUsesTid(s.glassSlots[i], target)) { s.glassSlots[i].valid = false; s.glassSlots[i].refs = null; }
            }
          }
          H.requestFrame();
        } catch (err) {
          if (s.texs.get(tid) === myEntry) s.texs.delete(tid);
        }
      }).catch(() => {
        if (s.texs.get(tid) === myEntry) s.texs.delete(tid);
      });
      return null;
    }
    gl.activeTexture(gl.TEXTURE1);
    glDrainError(gl);
    const tex = newTex();
    if (!tex) return null;
    gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, upW, upH, 0, gl.RGBA, gl.UNSIGNED_BYTE, upPx);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
    gl.generateMipmap(gl.TEXTURE_2D);
    if (glHasError(gl) || (gl.isContextLost && gl.isContextLost())) {
      gl.deleteTexture(tex);
      return null;
    }
    s.texs.set(tid, { tex, gen: 0, gamutP3: srcGamutP3 });
    return tex;
  }
  function invalidatePopupImage(tid) {
    if (!winsOpen) return;
    const target = Math.fround(tid);
    const hit = [];
    for (let i = 1; i < MB_WINS; i++) {
      const ps = wins[i];
      if (!ps || ps.closed || ps.closing) continue;
      let affected = !!(ps.texs && ps.texs.has(tid));
      if (!affected) {
        const gs = (i === winActive) ? glassSlots : ps.glassSlots;
        if (gs) {
          for (let j = 0; j < gs.length; j++) {
            if (slotUsesTid(gs[j], target)) { affected = true; break; }
          }
        }
      }
      if (!affected) {
        const ww = (i === winActive) ? wgpuWin : ps.wgpuWin;
        if (ww && ww.glassSlots) {
          for (let j = 0; j < ww.glassSlots.length; j++) {
            if (slotUsesTid(ww.glassSlots[j], target)) { affected = true; break; }
          }
        }
      }
      if (affected) hit.push(i);
    }
    slotsForget(tid);
    slotsInvalidateLayer(tid);
    for (let k = 0; k < hit.length; k++) {
      const i = hit[k];
      if (i === winActive) {
        cvOk = false;
        blPyCache = null;
        if (wgpuWin) wgpuWin.blPyCache = null;
      } else {
        const ps = wins[i];
        ps.cvOk = false;
        ps.blPyCache = null;
        if (ps.wgpuWin) ps.wgpuWin.blPyCache = null;
      }
    }
  }
  // a picture or stream let go: each window's texture of it too
  function slotsForget(tid) {
    if (!winsOpen) return;
    for (let i = 1; i < MB_WINS; i++) {
      const s = wins[i], e = s && s.texs.get(tid);
      if (!e) continue;
      s.texs.delete(tid);
      if (e.tex) {
        try { (i === winActive ? gl : s.gl).deleteTexture(e.tex); } catch (err) { /* its context gone */ }
      }
    }
  }
  // The atlas of the window in place (just made, or given back after its context was lost) made what the page's
  // holds: as much of it as is filled copied.
  function slotAtlas() {
    if (!wins[0] || !wins[0].atlasTex || !atlasTex) return;
    for (let p = 0; p < atlasUsed.length && p < atlasPagesN; p++) {
      const [w, h] = atlasUsed[p];
      if (!w || !h) continue;
      const px = texPixels(wins[0].gl, wins[0].atlasTex, w, h, p);
      if (!px) continue;
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D_ARRAY, atlasTex);
      gl.texSubImage3D(gl.TEXTURE_2D_ARRAY, 0, 0, 0, p, w, h, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
    }
  }

  // window `s` let go of (the person closed it, or the app, or the page goes), the page in place; told to the app
  // (`tell`) between events, its id kept from another window till then
  function slotGone(s, tellApp) {
    if (s.closed) return;
    if (winActive === s.wid) winUse(0);
    s.closed = true;
    for (const [id, g] of groups) if (g.owner === s.wid) groups.delete(id);
    winsOpen--;
    try {
      const w = s.win.innerWidth, h = s.win.innerHeight;
      if (s.role && w > 0 && h > 0) rolesKept.set(s.role, { w, h, left: s.win.screenX, top: s.win.screenY });
    } catch (e) { /* gone already */ }
    try { if (s.raf) s.win.cancelAnimationFrame(s.raf); } catch (e) { /* gone already */ }
    s.raf = 0;
    try { if (s.canvasAbort) s.canvasAbort.abort(); } catch (e) { /* gone already */ }
    s.canvasAbort = null;
    try { if (s.sizeObserver) s.sizeObserver.disconnect(); } catch (e) { /* gone already */ }
    s.sizeObserver = null;
    unbindWinP3Watch(s);
    if (s.wgpuWin) { destroyWgpuWin(s.wgpuWin); s.wgpuWin = null; }
    for (const e of s.texs.values()) { if (e.tex) { try { s.gl.deleteTexture(e.tex); } catch (err) { /* its context gone */ } } }
    s.texs.clear();
    // (all else its context holds, then the context itself: a closed popup's is not let go of while the page holds it)
    s.blPyCache = null;
    const sg = s.gl;
    if (sg) {
      try {
        for (const t of [s.atlasTex, s.standTex]) if (t) sg.deleteTexture(t);
        for (const l of s.lv || []) { sg.deleteTexture(l.t); sg.deleteFramebuffer(l.fb); }
        for (const l of s.lensLv || []) { sg.deleteTexture(l.t); sg.deleteFramebuffer(l.fb); }
        for (const l of s.blPy || []) { sg.deleteTexture(l.t); sg.deleteFramebuffer(l.fb); }
        for (const t of s.blTex || []) if (t) sg.deleteTexture(t);
        for (const fb of s.blFb || []) if (fb) sg.deleteFramebuffer(fb);
        for (const gs of s.glassSlots || []) {
          if (gs.bt) { sg.deleteFramebuffer(gs.bfb); sg.deleteTexture(gs.bt); }
        }
        for (const fb of s.adFb || []) if (fb) sg.deleteFramebuffer(fb);
        for (const t of s.adTex || []) if (t) sg.deleteTexture(t);
        if (s.adPeakFb) sg.deleteFramebuffer(s.adPeakFb);
        if (s.adPeakTex) sg.deleteTexture(s.adPeakTex);
        if (s.cv) { sg.deleteTexture(s.cv.t); sg.deleteFramebuffer(s.cv.fb); }
        if (s.cv2) { sg.deleteTexture(s.cv2.t); sg.deleteFramebuffer(s.cv2.fb); }
        if (s.quadBuf) sg.deleteBuffer(s.quadBuf);
        if (s.vao) sg.deleteVertexArray(s.vao);
        if (s.instTex) sg.deleteTexture(s.instTex);
        if (s.blCompTex) sg.deleteTexture(s.blCompTex);
        if (s.prewarmTarget) { sg.deleteFramebuffer(s.prewarmTarget.fb); sg.deleteTexture(s.prewarmTarget.t); }
        for (const kp of s.progs || []) if (kp && kp.p) sg.deleteProgram(kp.p);
        for (const pm of s.postProgs || []) if (pm && pm.p) sg.deleteProgram(pm.p);
        for (const pend of s.pendingProgs || []) dropPending(pend, sg);
        for (const pend of s.pendingPostProgs || []) dropPending(pend, sg);
        // (and what was started and not yet drawn with, where it closes before a frame took them)
        dropPendingFences(s.pendingFences, sg);
        for (const pend of [s.pendingFlat, s.pendingRect, s.pendingAd, s.pendingAdPeak]) dropPending(pend, sg);
        if (s.pvs) sg.deleteShader(s.pvs);
        if (s.progFlat) sg.deleteProgram(s.progFlat);
        if (s.progRect) sg.deleteProgram(s.progRect);
        if (s.adProg) sg.deleteProgram(s.adProg);
        if (s.adPeakProg) sg.deleteProgram(s.adPeakProg);
        if (s.veil) {
          dropPending(s.veil.pending, sg);
          if (s.veil.prog) sg.deleteProgram(s.veil.prog);
          for (const fb of s.veil.fb) if (fb) sg.deleteFramebuffer(fb);
          for (const t of s.veil.tex) if (t) sg.deleteTexture(t);
        }
        if (s.vs) sg.deleteShader(s.vs);
        if (s.vsAd) for (const shader of s.vsAd.values()) sg.deleteShader(shader);
        const loser = sg.getExtension('WEBGL_lose_context');
        if (loser) loser.loseContext();
      } catch (err) { /* its context gone */ }
    }
    clearPrewarmTimer(s.prewarmTimer, s.prewarmIsIdle);
    cancelShaderWaitSlot(s.shaderWaitRaf, s.win);
    Object.assign(s, {
      gl: null, vs: null, vsAd: null, prog: null, progs: new Array(PROGRAM_COUNT).fill(null), postProgs: new Array(POST_MODES + 1).fill(null), progFlat: null, ufVp: null, progRect: null, urVp: null, urScale: null, urTop: null, urBlur: null,
      extParallel: null, pvs: null, progsAll: false, pendingFlat: null, pendingRect: null, pendingPostProgs: new Array(POST_MODES + 1).fill(null), pendingAd: null, pendingAdPeak: null,
      glGen: (s.glGen || 0) + 1, prewarmQueued: false, prewarmTimer: 0, prewarmIsIdle: false, prewarmInFlight: null, prewarmPlan: null, prewarmPolls: 0, prewarmNeedIdle: false, prewarmTarget: null, shaderWaitRaf: 0, shaderWaitStart: 0, shaderWaitReadyCount: 0, shaderWaitHidden: false, shaderDeferred: false, presentedOnce: false, lastPresentAt: 0, startNeededGen: -1, startNeededScale: 0, startNeededPending: [], pendingFences: [], pendingProgs: new Array(PROGRAM_COUNT).fill(null),
      progGen: 0, progNow: null, vao: null, quadBuf: null, instTex: null, instTexRows: 0, blCompTex: null, glBound: null, maxTex2d: 2048, atlasTex: null, standTex: null,
      lv: null, lvW: 0, lvH: 0, bdTex: null, lensLv: null, lensW: 0, lensH: 0, lensOx: 0, lensOy: 0, lensVpW: 0, lensVpH: 0, lensPh: 0, blTex: [null, null, null, null], blFb: [null, null, null, null], blW: 0, blH: 0, blPy: null, blPyW: 0, blPyH: 0, blPyCache: null, glassSlots: makeGlassSlots(), glassSlotsClock: 0, glassFrameSeq: 0,
      adProg: null, ADU: {}, adPeakProg: null, ADPU: {}, adTex: [null, null], adFb: [null, null], adPeakTex: null, adPeakFb: null, adCur: 0, adSlots: makeAdSlots(), veil: makeVeil(),
      adLastTime: 0, adFrameSerial: 0, adSettling: false, adRaf: 0, adStreamsSeen: 0, adSameAgain: false, lastN: 0, lastR: 0, lastG: 0, lastB: 0, lastKept: false,
      f32: new Float32Array(INST), cv: null, cv2: null, cvOk: false, ufVpW: -1, ufVpH: -1, target: null, shiftHas: false, shiftCx: 0, shiftCy: 0, shiftCw: 0, shiftCh: 0, shiftDxPx: 0, shiftDyPx: 0, glassLightAngle: 0,
    });
    // (the views it showed, the app's still where it keeps them: out of its document, placed again where it next shows
    // one, H.viewPlace)
    for (const v of views.values()) {
      if (v.wid !== s.wid) continue;
      if (isVideo(v)) freeVideoPicture(v);
      v.clip.remove();
      v.layer = null;
      v.seen = null;
      if (v.kind === 3 && v.port) { v.port.close(); v.port = null; }
    }
    // (the app's state told again, without it: what is shown or in front may have gone with it)
    resumeDeferredIdlePrewarm();
    if (!tellApp) {
      if (wins[s.wid] === s) wins[s.wid] = null;
      if (H.tellState) H.tellState();
      return;
    }
    queueMicrotask(() => {
      if (wins[s.wid] === s) wins[s.wid] = null;
      if (outside) outside(OUTSIDE_WINDOW, s.wid, -1);
      if (H.tellState) H.tellState();
      H.requestFrame();
    });
  }

  // a frame of each window beside the page that has none asked for yet, at its own display's next
  function slotFrames() {
    for (let i = 1; i < MB_WINS; i++) {
      const s = wins[i];
      if (!s || s.closed || s.closing || s.pending) continue;
      if (s.win.closed) { slotGone(s, true); continue; }
      s.pending = true;
      s.raf = s.win.requestAnimationFrame((ts) => tickSlot(s, ts));
    }
  }
  function tickSlot(s, rafTs) {
    s.pending = false;
    s.raf = 0;
    if (stopped || s.closed || s.closing) return;
    if (s.win.closed) { slotGone(s, true); return; }
    if (!known || !cb || window.__done !== undefined) return;
    inWin(s.wid, () => {
      resize();
      inFrame = true;
      frameBegins();
      const t = frameTime(evClock(rafTs, s.win), s.frame);
      s.wake.at = -1;
      buildingFor = t;
      try {
        cb.frame(cssW, Math.max(1, cssH), dpr, t);
      } finally {
        buildingFor = -1;
        inFrame = false;
      }
    });
  }

  // A window opened beside the page for `what` (op 1): its id, 0 where the browser opened none (its popups blocked),
  // gave one of another origin or no WebGL 2 there.
  function windowOpen(what) {
    if (!windowsHere() || !wins[0] || !cb || activeBackendKind === 'pending' || activeBackendKind === 'none') return 0;
    let wid = 1;
    while (wid < MB_WINS && wins[wid]) wid++;
    if (wid >= MB_WINS) return 0;
    let spec = {};
    if (what.startsWith('{')) {
      try {
        const v = JSON.parse(what);
        if (v && typeof v === 'object') spec = v;
      } catch (e) { /* not JSON: what it shows, said to the app alone */ }
    }
    if (spec && spec.overlay === true) return 0;
    const num = (v) => (typeof v === 'number' && v > 0 && Number.isFinite(v) ? Math.round(v) : 0);
    const role = typeof spec.role === 'string' ? spec.role : '';
    const kept = role ? rolesKept.get(role) : null;
    const w = kept ? kept.w : num(spec.w) || Math.round(cssW || 900);
    const h = kept ? kept.h : num(spec.h) || Math.round(cssH || 700);
    const minW = num(spec.minW), minH = num(spec.minH);
    let left = kept ? kept.left : null, top = kept ? kept.top : null;
    // (one of the same role open: the new one a step down and right of it)
    for (let i = 1; i < MB_WINS; i++) {
      const s = liveSlot(i);
      if (!s || !role || s.role !== role) continue;
      try { left = s.win.screenX + 28; top = s.win.screenY + 28; } catch (e) { /* gone already */ }
    }
    const place = left === null || top === null ? '' : `,left=${Math.round(left)},top=${Math.round(top)}`;
    let child = null;
    try { child = window.open('about:blank', '', `popup=yes,width=${w},height=${h}${place}`); } catch (e) { child = null; }
    if (!child) return 0;
    let cdoc = null;
    try { cdoc = child.document; } catch (e) { cdoc = null; }
    if (!cdoc || !cdoc.body) {
      try { child.close(); } catch (e) { /* gone already */ }
      return 0;
    }
    // the page as the app's own page is (web/index.html): its ground, a canvas over all of it, the textarea at the caret
    const page = wins[0], pageDoc = document;
    let ground = '';
    try { ground = window.getComputedStyle(pageDoc.body).backgroundColor || ''; } catch (e) { ground = ''; }
    cdoc.title = String(spec.title || pageDoc.title || '');
    const style = cdoc.createElement('style');
    style.textContent = `html,body{margin:0;height:100%;overflow:hidden;overscroll-behavior:none;background:${ground || '#F5F5F7'}}` +
      'canvas{position:fixed;inset:0;width:100%;height:100%;touch-action:none;display:block;user-select:none;' +
      '-webkit-user-select:none;-webkit-touch-callout:none;z-index:1}' +
      'textarea{position:fixed;left:0;top:0;width:2px;height:20px;opacity:0;padding:0;border:0;resize:none;' +
      'white-space:pre;overflow-wrap:normal;overflow:hidden;font-size:16px;tab-size:8;pointer-events:none;caret-color:transparent;color:transparent;background:transparent;outline:none}';
    (cdoc.head || cdoc.documentElement).appendChild(style);
    const ccanvas = cdoc.createElement('canvas'), cta = cdoc.createElement('textarea');
    const pageTa = winActive === 0 ? ta : page.ta;
    for (const a of pageTa && pageTa.attributes ? [...pageTa.attributes] : []) {
      if (a.name !== 'id' && a.name !== 'style') cta.setAttribute(a.name, a.value);
    }
    cdoc.body.appendChild(ccanvas);
    cdoc.body.appendChild(cta);
    const cpw = makePasswordInput(cdoc, cta);
    const s = {
      wid, win: child, role, minW, minH, closed: false, closing: false, pending: false, raf: 0, wake: { at: -1 }, frame: { at: -1 },
      texs: new Map(),
      canvas: ccanvas, gl: null, vs: null, vsAd: null, prog: null, progs: new Array(PROGRAM_COUNT).fill(null), postProgs: new Array(POST_MODES + 1).fill(null), progFlat: null,
      extParallel: null, pvs: null, progsAll: false, pendingFlat: null, pendingRect: null, pendingPostProgs: new Array(POST_MODES + 1).fill(null), pendingAd: null, pendingAdPeak: null,
      glGen: 0, prewarmQueued: false, prewarmTimer: 0, prewarmIsIdle: false, prewarmInFlight: null, prewarmPlan: null, prewarmPolls: 0, prewarmNeedIdle: false, prewarmTarget: null, shaderWaitRaf: 0, shaderWaitStart: 0, shaderWaitReadyCount: 0, shaderWaitHidden: false, shaderDeferred: false, presentedOnce: false, lastPresentAt: 0, startNeededGen: -1, startNeededScale: 0, startNeededPending: [], pendingFences: [], pendingProgs: new Array(PROGRAM_COUNT).fill(null),
      ufVp: null, progRect: null, urVp: null, urScale: null, urTop: null, urBlur: null, progGen: 0, progNow: null, vao: null, quadBuf: null, instTex: null, instTexRows: 0, blCompTex: null, glBound: null, maxTex2d: 2048, atlasTex: null, standTex: null, ta: cta, pw: cpw,
      U: {}, cssW: 0, cssH: 0, dpr: child.devicePixelRatio || 1, rectLeft: 0, rectTop: 0, rectValid: false,
      sizeDirty: true, sizeObserver: null,
      lv: null, lvW: 0, lvH: 0, bdTex: null, lensLv: null, lensW: 0, lensH: 0, lensOx: 0, lensOy: 0, lensVpW: 0, lensVpH: 0, lensPh: 0, blTex: [null, null, null, null], blFb: [null, null, null, null], blW: 0, blH: 0, blPy: null, blPyW: 0, blPyH: 0, blPyCache: null, glassSlots: makeGlassSlots(), glassSlotsClock: 0, glassFrameSeq: 0,
      adProg: null, ADU: {}, adPeakProg: null, ADPU: {}, adTex: [null, null], adFb: [null, null], adPeakTex: null, adPeakFb: null, adCur: 0, adSlots: makeAdSlots(), veil: makeVeil(),
      adLastTime: 0, adFrameSerial: 0, adSettling: false, adRaf: 0, adStreamsSeen: 0, adSameAgain: false, lastN: 0, lastR: 0, lastG: 0, lastB: 0, lastKept: false,
      f32: new Float32Array(INST * 256), cv: null, cv2: null, cvOk: false, ufVpW: -1, ufVpH: -1, target: null, dirty: [],
      dirtyWhole: false, dirtyTold: false, shiftHas: false, shiftCx: 0, shiftCy: 0, shiftCw: 0, shiftCh: 0, shiftDxPx: 0, shiftDyPx: 0, missing: false, drewMissing: false, cutOn: false, glassLightAngle: 0,
      uploadedFor: -1, imeActive: false, composing: false, compHasData: false, imeX: 0, imeY: 0, imeH: 20, imePendingPos: null, taHad: '',
      imeKind: 0, viewLayer: null, under: null, coverBoxes: [], takePresses: null, doc: cdoc, hostWin: child,
      glassIdle: 0, wgpuWin: null, canvasAbort: null, rebindCanvasEl: null, activePointers: new Map(),
      surfaceGamutP3: 0, glGamutApplied: false, wgpuGamutApplied: false,
    };
    wins[wid] = s;
    winsOpen++;
    let made = false;
    inWin(wid, () => {
      try {
        if (activeBackendKind === 'webgpu') {
          if (!wgpuSetupPopupWindow(s)) throw new Error('WebGPU popup context setup failed');
        } else {
          setupGL();
          slotAtlas();
        }
        setupInput(child, wid);
        slotPage(s);
        made = true;
      } catch (e) {
        H.log('window ' + wid + ': ' + e);
      }
    });
    if (!made) {
      slotGone(s, false);
      try { child.close(); } catch (e) { /* gone already */ }
      return 0;
    }
    // (the app's state told again, with it: H.windows' 8 of it read as it opens)
    if (H.tellState) H.tellState();
    H.requestFrame();
    return wid;
  }
  // What a window beside the page answers of its own: the keys held, Escape kept from the browser, its least size, its
  // context lost and given back, its closing.
  function slotPage(s) {
    const win = s.win, wid = s.wid;
    const held = (e) => { modsNow = (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0); };
    for (const name of ['pointerdown', 'pointermove', 'pointerup', 'keydown', 'keyup', 'wheel']) {
      win.addEventListener(name, held, { capture: true, passive: true });
    }
    win.addEventListener('blur', () => { modsNow = 0; });
    // (its focus and its being seen: each window's own told the app, H.windows' 8)
    const told = () => { if (H.tellState) H.tellState(); };
    win.addEventListener('focus', told);
    win.addEventListener('blur', told);
    try { s.doc.addEventListener('visibilitychange', told); } catch (e) { /* gone already */ }
    if (colorGamutRequested === 1) bindWinP3Watch(s);
    win.addEventListener('keydown', (e) => {
      if (e.key === 'Escape' && !e.isComposing && e.keyCode !== 229 && !e.defaultPrevented) {
        escKept = e;
        e.preventDefault();
      }
    }, { capture: true });
    // (no smaller than the app said: a popup the page opened is one it may size)
    if (s.minW || s.minH) {
      win.addEventListener('resize', () => {
        const dw = Math.max(0, s.minW - win.innerWidth), dh = Math.max(0, s.minH - win.innerHeight);
        if (dw || dh) { try { win.resizeBy(dw, dh); } catch (e) { /* the browser's to refuse */ } }
      });
    }
    // (what the frames in it say goes to it, their parent)
    win.addEventListener('message', pageSaid);
    win.addEventListener('message', siteSaid);
    const gone = () => { if (!s.closed) slotGone(s, true); };
    win.addEventListener('pagehide', gone);
    win.addEventListener('unload', gone);
  }

  // What a window's document says of it (H.windows' 8): 1 shown (its tab or popup not hidden), | 2 it has the focus.
  const docBits = (d) => {
    // (in front only where shown, as the desktops' hosts have it)
    try { return d.visibilityState === 'visible' ? 1 | (d.hasFocus() ? 2 : 0) : 0; } catch (e) { return 0; }
  };
  // The app's as a whole (H.setAppState's tellState): 1 any window of the run shown, | 2 any with the focus.
  H.windowsNow = () => {
    let bits = docBits(document);
    for (let k = 1; k < MB_WINS; k++) {
      const s = liveSlot(k);
      if (s) bits |= docBits(s.doc);
    }
    return bits;
  };
  // Each window's of the run, as one string (H.setAppState's tellState: told as it changes).
  H.windowsSaid = () => {
    let out = String(docBits(document));
    for (let k = 1; k < MB_WINS; k++) {
      const s = liveSlot(k);
      if (s) out += ',' + k + ':' + docBits(s.doc);
    }
    return out;
  };
  H.windows = (op, wid, what) => {
    if (op === 0) return windowsHere() ? 1 : 0;
    if (op === 1) return windowOpen(String(what || ''));
    if (op === 2) {
      if (wid === 0) { try { window.focus(); } catch (e) { /* the browser's to refuse */ } return 1; }
      const s = liveSlot(wid);
      if (!s) return 0;
      if (s.win.closed) { slotGone(s, true); return 0; }
      try { s.win.focus(); } catch (e) { /* the browser's to refuse */ }
      return 1;
    }
    if (op === 3) {
      const s = liveSlot(wid);
      if (!s) return 0;
      // (not in the middle of what is handled now, which may be that window's own frame: once it is over)
      s.closing = true;
      queueMicrotask(() => {
        slotGone(s, false);
        try { s.win.close(); } catch (e) { /* gone already */ }
      });
      return 1;
    }
    if (op === 4) return winActive;
    if (op === 5) {
      const to = wid < 0 ? winActive : wid;
      const title = String(what || '');
      if (to === 0) { document.title = title; return 1; }
      const s = liveSlot(to);
      if (!s) return 0;
      try { s.doc.title = title; } catch (e) { return 0; }
      return 1;
    }
    // (what window `wid` is now: 8 | docBits, 0 none such)
    if (op === 8) {
      if (wid === 0) return 8 | docBits(document);
      const s = liveSlot(wid);
      return s ? 8 | docBits(s.doc) : 0;
    }
    return 0;
  };

  // ---- the page round the app: the keys held, the system's bars, its title and colour, its history ----
  // The keys held down that change what a press does (@hostapi.mods_held: shift 1, control 2, alt 4, command 8, as a
  // key's own are told), as the last input the window had says them; none once it is left (blurred, hidden), where its
  // keys' going up is never seen.
  let modsNow = 0;
  let escKept = null;
  let nonModKeyDownSeq = 0;
  const nonModKeysByWin = new Map();
  H.modsHeld = () => modsNow;
  H.nonModKeysHeld = () => {
    let n = 0;
    for (const s of nonModKeysByWin.values()) n += s.size;
    return n;
  };
  H.nonModKeyDownSeq = () => nonModKeyDownSeq;
  // How far the system reaches in over the canvas (a phone's notch, its home indicator: the page laid out under them,
  // index.html's viewport-fit=cover), as CSS's env(safe-area-inset-*) says, read off a probe padded by them; said on
  // the system's channel (@hostapi.system_said's `bars`) as it changes, none said while it is none. The soft keyboard
  // up, the app is laid out above it already (keyboardOver): nothing under it is the system's. (Said as it is found:
  // as the page's size is measured for a frame, resize, the app takes it between that frame and the next.)
  let barsProbe = null, barsSaid = '0,0,0,0', barsSetUp = false;
  function barsNow() {
    if (!barsProbe && document.body && document.body.appendChild) {
      barsProbe = document.createElement('div');
      const st = barsProbe.style;
      st.position = 'fixed';
      st.left = st.top = '0';
      st.width = st.height = '0';
      st.visibility = 'hidden';
      st.pointerEvents = 'none';
      st.paddingTop = 'env(safe-area-inset-top, 0px)';
      st.paddingRight = 'env(safe-area-inset-right, 0px)';
      st.paddingBottom = 'env(safe-area-inset-bottom, 0px)';
      st.paddingLeft = 'env(safe-area-inset-left, 0px)';
      document.body.appendChild(barsProbe);
    }
    if (!barsProbe || !window.getComputedStyle) return;
    const cs = window.getComputedStyle(barsProbe);
    const px = (v) => { const n = parseFloat(v); return n > 0 ? n : 0; };
    const top = px(cs.paddingTop), right = px(cs.paddingRight), left = px(cs.paddingLeft);
    const bottom = keyboardOver() > 0 ? 0 : px(cs.paddingBottom);
    const now = [top, bottom, left, right].join(',');
    if (now === barsSaid) return;
    barsSaid = now;
    H.post('system', JSON.stringify({ bars: { top, bottom, left, right } }));
  }
  H.barsNow = barsNow;
  // The page's history (@webpage.location, history_*: the app's calls `invar.page.*`, packages/webpage/src/webpage.pion): where it is (its
  // path, query and fragment), a place put on or in place of the one it is at, and back; a place the browser went to
  // itself (its back and forward, a person's swipe) said on @webpage.history_channel as `{"location": …}`.
  const where = () => location.pathname + location.search + location.hash;
  H.historyLocation = where;
  H.historyPush = (to) => { history.pushState(null, '', to); };
  H.historyReplace = (to) => { history.replaceState(null, '', to); };
  H.historyBack = () => { history.back(); };
  // The page's title and the colour of what the browser draws round it (its bar, what shows past the page's edges):
  // @webpage.set_title, set_theme_color (a CSS colour; "" the page's own again).
  H.setPageTitle = (t) => { document.title = t; };
  // The page's own title as it loaded (its <title>, which the site names itself in: @webpage.loaded_title), kept from
  // before the run gave the page one.
  H.loadedTitle = () => loadedTitle;
  H.setThemeColor = (c) => {
    const meta = document.querySelector && document.querySelector('meta[name="theme-color"]');
    if (meta) meta.setAttribute('content', c);
    document.documentElement.style.backgroundColor = c;
    if (document.body) document.body.style.backgroundColor = c;
  };
  function setupPage() {
    const held = (e) => { modsNow = (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0); };
    for (const name of ['pointerdown', 'pointermove', 'pointerup', 'keydown', 'keyup', 'wheel']) {
      window.addEventListener(name, held, { capture: true, passive: true });
    }
    const none = () => { modsNow = 0; };
    window.addEventListener('blur', none);
    document.addEventListener('visibilitychange', none);
    // Escape is the app's (a layer closed): kept from the browser, which would take it for its own (leaving its full
    // screen, its focus), but not from an input method composing, whose Escape calls its words off. The app is still
    // told it (setupInput's keydown).
    window.addEventListener('keydown', (e) => {
      if (e.key === 'Escape' && !e.isComposing && e.keyCode !== 229 && !e.defaultPrevented) {
        escKept = e;
        e.preventDefault();
      }
    }, { capture: true });
    // (and as the page's size is measured again: resize)
    const barsChanged = () => { barsNow(); };
    window.addEventListener('orientationchange', barsChanged);
    window.visualViewport?.addEventListener('resize', barsChanged);
    window.addEventListener('popstate', () => { H.post('history', JSON.stringify({ location: where() })); });
    barsSetUp = true;
    barsNow();
  }

  // ---- offscreen render: no frames, no input ----
  // The canvas the size a window's would be, its text at the list's scale; a frame is drawn into it as any
  // (H.present) and read back at once (the drawing buffer is not kept past the task), top row first.
  H.renderInit = (w, h, scale) => {
    deviceGen++;
    cancelWgpuPreprobe();
    destroyWgpuDevice();
    rendering = true;
    canvas = document.getElementById('c');
    if (canvasContextAcquired && canvas) {
      canvas = replaceCanvasNode(canvas, doc);
      if (wins[0]) wins[0].canvas = canvas;
    }
    if (viewLayer && canvas && canvas.style) canvas.style.zIndex = '1';
    canvasContextAcquired = false;
    canvasConfigured = false;
    cssW = w;
    cssH = h;
    if (dpr !== scale) clearGlyphAhead();
    dpr = scale;
    canvas.width = Math.round(w * scale);
    canvas.height = Math.round(h * scale);
    canvas.style.width = w + 'px';
    canvas.style.height = h + 'px';
    fallbackLocked = true;
    renderBackend = webglBackend;
    try {
      setupGL();
    } catch (e) {
      failGraphicsStartup('webgl2-failed', e);
      throw e;
    }
    markBackendReady(renderBackend.kind, null);
  };
  H.renderInitAsync = async (w, h, scale) => {
    rendering = true;
    canvas = document.getElementById('c');
    if (viewLayer && canvas && canvas.style) canvas.style.zIndex = '1';
    cssW = w;
    cssH = h;
    if (dpr !== scale) clearGlyphAhead();
    dpr = scale;
    canvas.width = Math.round(w * scale);
    canvas.height = Math.round(h * scale);
    canvas.style.width = w + 'px';
    canvas.style.height = h + 'px';
    if (activeBackendKind === 'webgpu' && wgpuWin) {
      wgpuWin.cvOk = false;
      wgpuWin.swapOk = false;
      lastKept = false;
    }
    return initGraphicsBackendAsync({ warmPipelines: true });
  };
  H.renderPixels = () => renderBackend.readCanvasRgba();
  H.renderPixelsAsync = async () => {
    if (renderBackend.kind === 'webgpu' && typeof renderBackend.readCanvasRgbaAsync === 'function') {
      return renderBackend.readCanvasRgbaAsync();
    }
    return renderBackend.readCanvasRgba();
  };
  H.renderInfo = () => renderBackend.info();
  // What glass's capture over the instances [start, end) of `count` in `buf` would blur with (grabOf), for a test to
  // check its blur against the other renderers'; the frame being drawn left as it is.
  H.renderGrabOf = (buf, start, end, count) => {
    const n = count * INST;
    const kept = f32;
    f32 = new Float32Array(n + INST);
    f32.set(buf.subarray(0, n));
    try {
      const m = grabOf(start, end, count);
      if (!m) return null;
      return { dualScale: m.dualScale, dualW: m.dualW, dualWsp: m.dualWsp, k: m.k, sg: m.sg, sp: m.sp };
    } finally {
      f32 = kept;
    }
  };

  // ---- the device beyond the window (packages/hostapi/src/device.pion) ----
  // A key catcher's focus (keyCatch: the textarea's keys, above); the soft keyboard's height (keyboardOver); the
  // clipboard read and written where the page may (navigator.clipboard: a picture of another kind made a PNG through a
  // canvas; refused or absent, read as empty); the screen kept on (a wake lock); no haptics.
  let catching = false;
  H.keyCatch = (on) => { catching = !!on; };
  // How far the soft keyboard reaches over the canvas's foot, in points. A phone's browser puts it over the page and
  // leaves the page's size alone (Safari always, Chrome since 108): only the visual viewport ends above it. None while
  // the page is pinched in (less of it shown, with no keyboard), nor for less than a point (a browser zoomed to a
  // fraction rounds the two apart).
  function keyboardOver() {
    // (a window beside the page is a desktop's: no soft keyboard over it)
    if (winActive !== 0) return 0;
    const v = window.visualViewport;
    if (!v || Math.abs(v.scale - 1) > 0.001) return 0;
    const over = cssH - v.height - v.offsetTop;
    return over >= 1 ? over : 0;
  }
  H.imeInset = keyboardOver;
  // A clipboard picture is an attachment, as a copied file is. Transports check their own bounds when sending it.
  const PNG_MAX = 1 << 30, SOURCE_MAX = 32 << 20, PIXELS_MAX = 16 * 1024 * 1024;
  const clips = new Map();
  let clipNext = 1;
  // what the browser's last paste had of files, for the app's read of the clipboard it set off (setupInput's `pasted`)
  let pasteHeld = null;
  // the command key of the system the page is on, as the app's ⌘V is said (@hostapi.keys_platform: ⌘ on Apple's)
  const keysCmd = () => (/mac|iphone|ipad|ipod|ios/i.test((navigator.userAgentData && navigator.userAgentData.platform) || navigator.platform || '') ? 8 : 2);
  async function asPng(blob) {
    if (blob.type === 'image/png') return blob.size <= PNG_MAX ? [1, new Uint8Array(await blob.arrayBuffer())] : [2, null];
    if (blob.size > SOURCE_MAX) return [2, null];
    const bmp = await createImageBitmap(blob);
    const c = document.createElement('canvas');
    try {
      if (bmp.width * bmp.height > PIXELS_MAX) return [2, null];
      c.width = bmp.width;
      c.height = bmp.height;
      c.getContext('2d').drawImage(bmp, 0, 0);
    } finally {
      bmp.close();
    }
    const png = await new Promise((r) => c.toBlob(r, 'image/png'));
    if (!png) return [3, null];
    return png.size <= PNG_MAX ? [1, new Uint8Array(await png.arrayBuffer())] : [2, null];
  }
  H.clipRead = () => {
    const id = clipNext++;
    const r = { state: 0, text: '', picture: 0, png: new Uint8Array(0), files: [] };
    clips.set(id, r);
    const held = pasteHeld;
    pasteHeld = null;
    (async () => {
      const cl = navigator.clipboard;
      try {
        if (held) {
          // the paste's own files (the browser's paste event: H's `pasted`), read whole up to the most a file is read
          // (@hostapi.clip_file_max); its words beside them
          r.text = held.text;
          for (const f of held.files) {
            if (f.size > 1024 * 1024 * 1024) continue;
            r.files.push([f.name || (f.type.startsWith('image/') ? 'image.png' : 'file'), new Uint8Array(await f.arrayBuffer())]);
          }
        } else if (cl && cl.read) {
          for (const item of await cl.read()) {
            if (item.types.includes('text/plain')) r.text = await (await item.getType('text/plain')).text();
            const t = item.types.find((x) => x.startsWith('image/'));
            if (t) {
              try {
                const [k, b] = await asPng(await item.getType(t));
                r.picture = k;
                if (b) r.png = b;
              } catch (e) {
                r.picture = 3;
              }
            }
            break;
          }
        } else if (cl && cl.readText) {
          r.text = await cl.readText();
        }
      } catch (e) {
        // not allowed (no permission, the page not focused): read as empty; a browser whose read() refuses what its
        // readText() gives (a WebView's, Firefox's before 127) asked for the words alone
        if (!held && !r.text && !r.picture && cl && cl.readText) {
          try {
            r.text = await cl.readText();
          } catch (e2) {
            // not allowed either: read as empty
          }
        }
      }
      r.state = 1;
      tell(OUTSIDE_CLIP, id, 1);
      H.requestFrame();
    })();
    return id;
  };
  H.clipState = (id) => (clips.has(id) ? clips.get(id).state : -1);
  H.clipPicture = (id) => (clips.get(id) || {}).picture || 0;
  H.clipText = (id) => (clips.get(id) || {}).text || '';
  H.clipPng = (id) => (clips.get(id) || {}).png || new Uint8Array(0);
  // (a page reads files off the clipboard only in a paste: the browser's paste event has them, not navigator.clipboard)
  H.clipFiles = (id) => (clips.get(id) || {}).files?.length || 0;
  H.clipFileName = (id, i) => (clips.get(id) || {}).files?.[i]?.[0] || '';
  H.clipFile = (id, i) => (clips.get(id) || {}).files?.[i]?.[1] || new Uint8Array(0);
  H.clipEnd = (id) => { clips.delete(id); };
  H.clipSet = (text, png, label) => {
    const cl = navigator.clipboard;
    if (!cl) return Promise.resolve(false);
    try {
      if (png && png.length && typeof ClipboardItem !== 'undefined' && cl.write) {
        return cl.write([new ClipboardItem({ 'image/png': new Blob([png], { type: 'image/png' }) })]).then(() => true, () => false);
      }
      if (cl.writeText) {
        return cl.writeText(text).then(() => true, () => false);
      }
      return Promise.resolve(false);
    } catch (e) {
      return Promise.resolve(false);
    }
  };
  let wake = null, wakeWanted = false;
  H.keepAwake = (on) => {
    wakeWanted = !!on;
    if (on && !wake && navigator.wakeLock) {
      navigator.wakeLock.request('screen').then((w) => {
        if (!wakeWanted) { w.release(); return; }
        wake = w;
        w.addEventListener('release', () => { if (wake === w) wake = null; });
      }).catch(() => {});
    } else if (!on && wake) {
      wake.release().catch(() => {});
      wake = null;
    }
  };
  // (a page lets its wake lock go when hidden: taken again as it is shown)
  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible' && wakeWanted && !wake) H.keepAwake(true);
  });
  H.haptic = () => {};

  globalThis.__mbhost = H;

  // Eagerly pre-probe WebGPU adapter/device, load companion module in parallel, and compile core WGSL
  // on desktop (or when explicitly requested), without touching <canvas> (zero mobile / explicit WebGL2 overhead).
  if (wantsWebGPU() && safeNavigatorGpu()) {
    startWgpuPreprobe();
  }
})();
