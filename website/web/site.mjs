// Official Invar site controller: bilingual copy, Dark/Light polarity, interactive whole-set diff vs direct update,
// live packages/lg WebGL2 iPhone demo frame, and scroll choreography.
const clamp01 = (v) => Math.max(0, Math.min(1, v));

export async function initSite({ sculpture, brandKey }) {
  const root = document.documentElement;
  const qs = new URLSearchParams(location.search);
  const isSnap = qs.has('snap');
  if (isSnap) {
    root.classList.add('snap-mode');
    document.body.classList.add('snap-mode');
  }
  const langHooks = [];
  const themeHooks = [];

  // ── Language (EN default, instant ZH toggle)
  const savedLang = (() => { try { return localStorage.getItem('pi_lang'); } catch { return null; } })();
  let lang = qs.get('lang') || savedLang || 'en';
  if (lang !== 'en' && lang !== 'zh') lang = 'en';
  const applyLang = (next) => {
    lang = next;
    root.lang = lang === 'zh' ? 'zh-CN' : 'en';
    document.querySelectorAll('[data-en][data-zh]').forEach((el) => {
      el.textContent = lang === 'zh' ? el.dataset.zh : el.dataset.en;
    });
    document.querySelectorAll('[data-lang-btn]').forEach((b) => b.classList.toggle('is-on', b.dataset.langBtn === lang));
    try { localStorage.setItem('pi_lang', lang); } catch {}
    langHooks.forEach((fn) => fn());
  };
  applyLang(lang);
  document.querySelectorAll('[data-lang-btn]').forEach((b) => b.addEventListener('click', () => applyLang(b.dataset.langBtn)));

  // ── Theme: auto follows the OS, dark / daylight are explicit. One polarity for the whole page.
  const qsTheme = qs.get('theme');
  const savedTheme = (() => { try { return localStorage.getItem('pi_theme'); } catch { return null; } })();
  const validTheme = (t) => t === 'dark' || t === 'daylight' || t === 'auto';
  let themeMode = validTheme(qsTheme) ? qsTheme : (validTheme(savedTheme) ? savedTheme : 'auto');
  const lightMQ = window.matchMedia ? window.matchMedia('(prefers-color-scheme: light)') : null;
  const resolveLight = (mode) => (mode === 'daylight' ? true : (mode === 'dark' ? false : Boolean(lightMQ && lightMQ.matches)));
  let currentLightUI = resolveLight(themeMode);
  let backdropCtrl = null;
  const themeBtn = document.querySelector('[data-theme-cycle]');
  const themeLabel = () => {
    if (!themeBtn) return;
    const map = lang === 'zh' ? { auto: '主题：跟随系统', dark: '主题：暗场', daylight: '主题：亮场' } : { auto: 'Theme: auto', dark: 'Theme: dark', daylight: 'Theme: light' };
    themeBtn.setAttribute('aria-label', map[themeMode]);
    themeBtn.title = map[themeMode];
  };
  langHooks.push(themeLabel);
  const applyThemeMode = (next, persist) => {
    themeMode = next;
    currentLightUI = resolveLight(themeMode);
    root.dataset.themeMode = themeMode;
    root.classList.toggle('in-light', currentLightUI);
    // Themed screenshots carry no `src` in the markup: only the file for the current polarity is ever fetched.
    document.querySelectorAll('img[data-dark-src][data-light-src]').forEach((img) => {
      const want = currentLightUI ? img.dataset.lightSrc : img.dataset.darkSrc;
      if (img.getAttribute('src') !== want) img.src = want;
    });
    themeLabel();
    if (persist) { try { localStorage.setItem('pi_theme', themeMode); } catch {} }
    if (backdropCtrl) backdropCtrl.setTheme(currentLightUI ? 'daylight' : 'dark');
    themeHooks.forEach((fn) => fn());
  };
  applyThemeMode(themeMode, false);
  if (lightMQ && lightMQ.addEventListener) lightMQ.addEventListener('change', () => { if (themeMode === 'auto') applyThemeMode('auto', false); });
  // Theme reveal in pixel blocks. The viewport is a grid of square cells; a front travels from (cx, cy) to the
  // farthest corner, and each cell it reaches grows from its centre in four steps (a quarter of the cell at a
  // time) until it is full. One clip path per display frame on the new image, so every edge stays on the grid.
  const pixelReveal = (cx, cy) => {
    const vw = window.innerWidth, vh = window.innerHeight;
    // About 36 cells along the longer side, in multiples of 8px so that every growth step lands on whole pixels.
    const cell = Math.max(24, Math.round(Math.max(vw, vh) / 288) * 8);
    const cols = Math.ceil(vw / cell), rows = Math.ceil(vh / cell);
    const reach = Math.hypot(Math.max(cx, vw - cx), Math.max(cy, vh - cy));
    const BAND = 0.2, STEPS = 4, FRAMES = 36;
    const dist = new Float32Array(cols * rows);
    for (let r = 0; r < rows; r++) for (let c = 0; c < cols; c++) dist[r * cols + c] = Math.hypot((c + 0.5) * cell - cx, (r + 0.5) * cell - cy) / reach;
    // Critically damped spring, cut where it still moves at 29% of its top speed: the front gathers speed and
    // sweeps, and the last cells in the far corner fill without a crawl.
    const spring = (x) => (1 - (1 + 3.5 * x) * Math.exp(-3.5 * x)) / (1 - 4.5 * Math.exp(-3.5));
    const frames = [];
    for (let f = 0; f <= FRAMES; f++) {
      const front = spring(f / FRAMES) * (1 + BAND);
      let d = '';
      for (let r = 0; r < rows; r++) {
        const y = r * cell;
        for (let c = 0; c < cols; c++) {
          const q = (front - dist[r * cols + c]) / BAND;
          if (q <= 0) continue;
          if (q >= 1) {
            // A run of full cells is one rectangle, 1px over its right and bottom neighbours so that no seam
            // shows between rows at fractional device pixel ratios.
            const c0 = c;
            while (c + 1 < cols && (front - dist[r * cols + c + 1]) / BAND >= 1) c++;
            d += `M${c0 * cell} ${y}h${(c - c0 + 1) * cell + 1}v${cell + 1}H${c0 * cell}z`;
          } else {
            const side = Math.ceil(q * STEPS) / STEPS * cell, o = (cell - side) / 2;
            d += `M${c * cell + o} ${y + o}h${side}v${side}h${-side}z`;
          }
        }
      }
      frames.push({ clipPath: `path("${d || 'M0 0z'}")`, easing: 'step-end' });
    }
    root.animate(frames, { duration: FRAMES * 1000 / 60, pseudoElement: '::view-transition-new(root)', fill: 'both' });
  };
  let themeVt = null;
  let themeAsked = themeMode;
  const reducedMotion = Boolean(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches);
  if (themeBtn) {
    const order = ['auto', 'dark', 'daylight'];
    themeBtn.addEventListener('click', () => {
      // Step from the mode already asked for: a second click inside a running reveal must advance, not repeat.
      const wasLight = resolveLight(themeAsked);
      const next = order[(order.indexOf(themeAsked) + 1) % order.length];
      themeAsked = next;
      // Same polarity (auto -> dark on a dark OS): nothing visible changes, so nothing animates.
      // Otherwise the new polarity arrives as pixel blocks growing outwards from this button (View Transitions
      // API): the DOM and the 3D backdrop change as one image. Without the API, or with reduced motion, it is
      // an instant swap.
      const flips = resolveLight(next) !== wasLight;
      if (!flips || reducedMotion || isSnap || typeof document.startViewTransition !== 'function') { applyThemeMode(next, true); return; }
      const r = themeBtn.getBoundingClientRect();
      const cx = r.left + r.width / 2, cy = r.top + r.height / 2;
      root.classList.add('is-theme-vt');
      const vt = document.startViewTransition(async () => {
        // Apply the latest request, not the one this click captured: a skipped transition still runs its
        // callback, possibly after a newer click was already applied.
        applyThemeMode(themeAsked, true);
        // Images of the other polarity (plates, themed screenshots) are fetched only now. Hold the reveal until
        // the ones on screen have pixels (600 ms at most), so the blocks never open onto an empty frame.
        const vh = window.innerHeight;
        const pending = Array.from(document.querySelectorAll('.mobile-plate-img, img[data-dark-src][data-light-src]')).filter((img) => {
          if (img.offsetParent === null || (img.complete && img.naturalWidth > 0)) return false;
          const box = img.getBoundingClientRect();
          return box.bottom > 0 && box.top < vh;
        });
        if (pending.length) {
          pending.forEach((img) => { img.loading = 'eager'; });
          await Promise.race([Promise.all(pending.map((img) => img.decode().catch(() => {}))), new Promise((done) => setTimeout(done, 600))]);
        }
      });
      themeVt = vt;
      // A second click before the reveal ends skips this transition: that rejects `ready`, which is expected.
      // If the clip cannot be animated, both images have no animation left and the swap is instant.
      vt.ready.then(() => pixelReveal(cx, cy)).catch(() => {});
      vt.finished.finally(() => { if (themeVt === vt) { themeVt = null; root.classList.remove('is-theme-vt'); } });
    });
  }

  // ── Copy buttons
  const copyText = async (text) => {
    try {
      if (navigator.clipboard && window.isSecureContext) { await navigator.clipboard.writeText(text); return true; }
    } catch {}
    try {
      const back = document.activeElement;
      const ta = document.createElement('textarea');
      ta.value = text;
      ta.setAttribute('readonly', '');
      ta.style.cssText = 'position:fixed;top:0;left:0;opacity:0';
      document.body.appendChild(ta);
      ta.select();
      const ok = document.execCommand('copy');
      ta.remove();
      if (back && typeof back.focus === 'function') back.focus({ preventScroll: true });
      return ok;
    } catch { return false; }
  };
  // The visible tag swap is decoration (aria-hidden); assistive tech hears it from this status region.
  const copyStatus = document.createElement('div');
  copyStatus.className = 'sr-only';
  copyStatus.setAttribute('role', 'status');
  document.body.appendChild(copyStatus);
  document.querySelectorAll('[data-copy]').forEach((btn) => {
    let timer = 0;
    btn.addEventListener('click', async () => {
      // Only say "Copied" when something reached the clipboard.
      if (!(await copyText(btn.dataset.copy))) return;
      btn.classList.add('is-copied');
      copyStatus.textContent = lang === 'zh' ? '已复制' : 'Copied';
      clearTimeout(timer);
      timer = setTimeout(() => { btn.classList.remove('is-copied'); copyStatus.textContent = ''; }, 1400);
    });
  });

  // ── Segmented controls: one selection pill that slides between segments (never two pills cross-fading).
  // A clipped overlay repeats the labels in the selected colours, so text inverts exactly where the pill is.
  const segs = [];
  const measureSeg = (seg) => {
    const on = seg.el.querySelector(':scope > .is-on');
    if (!on) return;
    // Fractional boxes: offsetLeft/offsetWidth round each side on its own and leave the pill a pixel off.
    const box = seg.el.getBoundingClientRect();
    const r = on.getBoundingClientRect();
    seg.el.style.setProperty('--seg-l', `${(r.left - box.left).toFixed(2)}px`);
    seg.el.style.setProperty('--seg-r', `${(box.right - r.right).toFixed(2)}px`);
  };
  const syncSegs = () => segs.forEach(measureSeg);
  document.querySelectorAll('.seg').forEach((el) => {
    const items = Array.from(el.children);
    const hi = document.createElement('div');
    hi.className = 'seg-hi';
    hi.setAttribute('aria-hidden', 'true');
    for (const it of items) {
      const sp = document.createElement('span');
      sp.textContent = it.textContent;
      if (it.dataset.en && it.dataset.zh) { sp.dataset.en = it.dataset.en; sp.dataset.zh = it.dataset.zh; }
      hi.appendChild(sp);
    }
    el.appendChild(hi);
    const seg = { el };
    segs.push(seg);
    measureSeg(seg);
    el.classList.add('has-thumb');
    new MutationObserver(() => measureSeg(seg)).observe(el, { subtree: true, attributes: true, attributeFilter: ['class'] });
    if ('ResizeObserver' in window) new ResizeObserver(() => measureSeg(seg)).observe(el);
  });
  langHooks.push(syncSegs);
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(syncSegs);
  // The first placement is a fact, not an event: arm the slide only after it has been painted.
  requestAnimationFrame(() => requestAnimationFrame(() => segs.forEach((seg) => seg.el.classList.add('is-armed'))));

  const onceVisible = (el, fn, threshold = 0.35) => {
    if (!el) return;
    if (isSnap || !('IntersectionObserver' in window)) { fn(); return; }
    const io = new IntersectionObserver((es) => { if (es.some((e) => e.isIntersecting)) { io.disconnect(); fn(); } }, { threshold });
    io.observe(el);
  };
  const whileVisible = (el, onChange) => {
    if (!el || !('IntersectionObserver' in window)) { onChange(true); return; }
    new IntersectionObserver((es) => onChange(es[es.length - 1].isIntersecting), { threshold: 0.2 }).observe(el);
  };

  // ── Visual exhibits, true linear scale, real wall times
  const showRoot = document.getElementById('native-showcase');
  let showFrame = null;
  if (showRoot) {
    showFrame = showRoot.querySelector('.show-frame');
    const pills = showRoot.querySelectorAll('[data-shot-tab]');
    const shots = showRoot.querySelectorAll('[data-shot-id]');
    const capEl = showRoot.querySelector('[data-shot-cap]');
    const linkEl = showRoot.querySelector('[data-shot-link]');
    const META = {
      arc: { ar: '1600 / 1089', en: 'Invar Arc. 259 components, drawn at 2× by the Metal renderer.', zh: 'Invar Arc：259 个组件，Metal 渲染器 2× 直出。', href: 'https://github.com/AFK-surf/invar-arc', link: 'AFK-surf/invar-arc ↗' },
      pinshot: { ar: '1600 / 912', en: 'PinShot. Screenshots, markup, OCR and 120 fps recording.', zh: 'PinShot：截图、标注、OCR 与 120 fps 录屏。', href: 'https://github.com/AFK-surf/pinshot', link: 'AFK-surf/pinshot ↗' },
      screenreplay: { ar: '1600 / 1002', en: 'ScreenReplay. Hardware-encoded desktop timeline replay.', zh: 'ScreenReplay：硬件编码的桌面时间线回放。', href: 'https://github.com/AFK-surf/screenreplay', link: 'AFK-surf/screenreplay ↗' },
    };
    let active = 'arc';
    // Only the first frame is part of the page load. The other two are fetched once the visitor shows
    // interest (the section is on screen and the browser is idle, or a tab is hovered, focused or chosen).
    const ensureShots = () => shots.forEach((img) => {
      if (img.dataset.src && !img.getAttribute('src')) img.src = img.dataset.src;
    });
    const activate = (id) => {
      active = id;
      if (id !== 'arc') ensureShots();
      const m = META[id];
      pills.forEach((b) => b.classList.toggle('is-on', b.dataset.shotTab === id));
      // Swap frames only once the chosen one has pixels: the current frame stays up while it loads.
      const target = Array.from(shots).find((img) => img.dataset.shotId === id);
      const reveal = () => {
        if (active !== id) return;
        shots.forEach((img) => img.classList.toggle('is-on', img === target));
        showFrame.style.setProperty('--ar', m.ar);
      };
      if (target.complete && target.naturalWidth > 0) reveal();
      else target.addEventListener('load', reveal, { once: true });
      capEl.textContent = lang === 'zh' ? m.zh : m.en;
      linkEl.href = m.href;
      linkEl.textContent = m.link;
    };
    pills.forEach((b) => {
      b.addEventListener('click', () => activate(b.dataset.shotTab));
      b.addEventListener('pointerenter', ensureShots, { once: true });
      b.addEventListener('focus', ensureShots, { once: true });
    });
    langHooks.push(() => activate(active));
    activate('arc');
    if (isSnap) ensureShots();
    else onceVisible(showRoot, () => (window.requestIdleCallback ? requestIdleCallback(ensureShots, { timeout: 3000 }) : setTimeout(ensureShots, 1200)), 0.05);
  }

  // ── Invar 02: one +1, shown twice. One array of values is the only state; both tables render from it, so every
  // click adds exactly one and the two sides can never disagree. The whole-set diff (left) checks every cell: its rule
  // sweeps across the set and each checked rule stays mid grey. Invar (right) writes the one cell: only its rule
  // lights. Both roll that number at the same moment and keep its rule darkest, so the end state still shows the
  // difference after the motion is gone.
  const sxRoot = document.getElementById('signals-vs-vdom');
  if (sxRoot) {
    const values = [12, 48, 7, 96, 31, 5, 64, 20];
    const ROLL_MS = 240, STEP_MS = 34, MARK_MS = 220;
    const ease = 'cubic-bezier(0.2, 0.8, 0.2, 1)';
    // One number as drawn in a cell (rolling or still): from four digits on it shrinks to 3.4 / digits em so that it
    // fits the cell's width, centred in the cell's unchanged height; up to three digits it is untouched.
    const numberSpan = (v) => {
      const span = document.createElement('span');
      span.className = 'sx-v';
      span.textContent = String(v);
      if (span.textContent.length >= 4) span.style.fontSize = `${(3.4 / span.textContent.length).toFixed(4)}em`;
      return span;
    };
    const sides = Array.from(sxRoot.querySelectorAll('[data-sx]')).map((el) => {
      const grid = el.querySelector('.sx-grid');
      grid.innerHTML = values.map((v, i) => `<button type="button" class="sx-cell" data-i="${i}"><span class="sx-num num"></span><i class="sx-mark" aria-hidden="true"></i></button>`).join('');
      grid.querySelectorAll('.sx-num').forEach((num, i) => num.appendChild(numberSpan(values[i])));
      const cells = Array.from(grid.children);
      return { scan: el.dataset.sx === 'scan', grid, cells, marks: cells.map((c) => c.querySelector('.sx-mark')) };
    });
    const label = (i) => (lang === 'zh' ? `${values[i]}，加 1` : `${values[i]}, add 1`);
    const labelAll = () => sides.forEach((sd) => {
      sd.grid.setAttribute('aria-label', lang === 'zh' ? sd.grid.dataset.ariaZh : sd.grid.dataset.ariaEn);
      sd.cells.forEach((c, i) => c.setAttribute('aria-label', label(i)));
    });
    langHooks.push(labelAll);
    labelAll();
    let live = true;
    // Off screen or in a background tab nothing is left running: every animation jumps to its end state.
    const settle = () => {
      sxRoot.getAnimations({ subtree: true }).forEach((a) => a.finish());
      sxRoot.querySelectorAll('.sx-v:not(:last-child)').forEach((n) => n.remove());
    };
    // The digit roll: the old number leaves upwards and the new one arrives from below. A click inside a running roll
    // starts from where the visible number is, so fast clicks keep moving instead of snapping back.
    const roll = (cell, i) => {
      const num = cell.querySelector('.sx-num');
      num.querySelectorAll('.sx-v:not(:last-child)').forEach((n) => n.remove());
      const cur = num.lastElementChild;
      const moving = cur.getAnimations().length > 0;
      const fromY = moving ? new DOMMatrixReadOnly(getComputedStyle(cur).transform).m42 : 0;
      const fromO = moving ? Number(getComputedStyle(cur).opacity) : 1;
      cur.getAnimations().forEach((a) => a.cancel());
      const next = numberSpan(values[i]);
      num.appendChild(next);
      cur.animate([{ transform: `translateY(${fromY}px)`, opacity: fromO }, { transform: 'translateY(-100%)', opacity: 0 }], { duration: ROLL_MS, easing: ease, fill: 'forwards' })
        .finished.then(() => cur.remove(), () => {});
      next.animate([{ transform: 'translateY(100%)', opacity: 0 }, { transform: 'translateY(0)', opacity: 1 }], { duration: ROLL_MS, easing: ease });
    };
    const draw = (i, animate) => {
      sides.forEach((sd) => {
        // Each rule's look right now (mid-animation included), so a new +1 moves on from what is on screen.
        const from = animate ? sd.marks.map((m) => { const cs = getComputedStyle(m); return { opacity: cs.opacity, transform: cs.transform }; }) : null;
        if (animate) sd.marks.forEach((m) => m.getAnimations().forEach((a) => a.cancel()));
        sd.cells.forEach((c, k) => {
          c.classList.toggle('is-last', k === i);
          c.classList.toggle('is-seen', sd.scan);
        });
        sd.cells[i].setAttribute('aria-label', label(i));
        if (!animate) {
          sd.cells[i].querySelector('.sx-num').replaceChildren(numberSpan(values[i]));
          return;
        }
        roll(sd.cells[i], i);
        sd.marks.forEach((m, k) => {
          // (the end of every rule animation is its class state: no keyframe at offset 1)
          const start = { offset: 0, opacity: from[k].opacity, transform: from[k].transform };
          if (sd.scan) {
            // The diff checks the whole set in reading order: each rule flashes as it is reached, then settles.
            m.animate([start, { offset: 0.3, opacity: 1, transform: 'none' }], { duration: MARK_MS, delay: k * STEP_MS, easing: 'ease-out', fill: 'backwards' });
          } else if (k === i) {
            m.animate([{ offset: 0, opacity: 1, transform: 'scaleX(0)' }], { duration: MARK_MS, easing: ease });
          } else if (from[k].opacity !== getComputedStyle(m).opacity) {
            m.animate([start], { duration: MARK_MS, easing: 'ease-out' });
          }
        });
      });
    };
    const bump = (i, animate) => {
      values[i] += 1;
      draw(i, animate && live && !reducedMotion && !isSnap);
    };
    let touched = false;
    sides.forEach((sd) => sd.cells.forEach((c, i) => {
      c.addEventListener('click', () => { touched = true; bump(i, true); });
      // Arrow keys move between the eight numbers of one table; Enter and Space are the button's own.
      c.addEventListener('keydown', (e) => {
        const step = { ArrowRight: 1, ArrowLeft: -1, ArrowDown: 4, ArrowUp: -4 }[e.key];
        if (step === undefined) return;
        const to = i + step;
        if (to < 0 || to >= sd.cells.length) return;
        e.preventDefault();
        sd.cells[to].focus();
      });
    }));
    // One +1 on cell 5 is shown once: played when both tables' cell 5 are fully on screen below the fixed top bar (on a
    // screen too short for both, the Invar table's alone), or, for snap mode and reduced motion, already applied at
    // load. Any click by the visitor cancels it; after that only the visitor adds.
    const DEMO = 5;
    if (isSnap || reducedMotion) bump(DEMO, false);
    else {
      let seen = false, demoTimer = 0, demoDone = false, io = null, ro = null;
      live = false;
      const full = new Map();
      const targets = sides.map((sd) => sd.cells[DEMO]);
      const topbar = document.querySelector('.topbar');
      const barH = () => (topbar ? Math.ceil(topbar.getBoundingClientRect().height) : 0);
      const demoInView = () => {
        if (targets.every((c) => full.get(c))) return true;
        // (both cannot be fully in the space below the bar at once: from the top of the upper one to the bottom of the
        // lower one)
        const [a, z] = targets.map((c) => c.getBoundingClientRect());
        const span = Math.max(a.bottom, z.bottom) - Math.min(a.top, z.top);
        return span > window.innerHeight - barH() && Boolean(full.get(targets[1]));
      };
      const release = () => {
        if (io) { io.disconnect(); io = null; }
        if (ro) { ro.disconnect(); ro = null; }
        clearTimeout(demoTimer);
        demoTimer = 0;
      };
      const armDemo = () => {
        if (demoDone || touched) { release(); return; }
        const ready = live && demoInView();
        if (ready && !demoTimer) {
          demoTimer = setTimeout(() => {
            demoTimer = 0;
            if (demoDone || touched || !live || !demoInView()) return;
            demoDone = true;
            release();
            bump(DEMO, true);
          }, 500);
        } else if (!ready && demoTimer) { clearTimeout(demoTimer); demoTimer = 0; }
      };
      sides.forEach((sd) => sd.cells.forEach((c) => c.addEventListener('click', () => { demoDone = true; armDemo(); })));
      // The viewing area starts under the top bar: the observer's top edge moves down by the bar's height, and is
      // rebuilt (its old readings dropped) whenever that height changes.
      const watch = () => {
        if (io) io.disconnect();
        full.clear();
        if (demoDone || touched) return;
        io = new IntersectionObserver((es) => {
          es.forEach((e) => full.set(e.target, e.isIntersecting && e.intersectionRatio >= 0.99));
          armDemo();
        }, { rootMargin: `-${barH()}px 0px 0px 0px`, threshold: [0, 0.99, 1] });
        targets.forEach((c) => io.observe(c));
        armDemo();
      };
      if ('IntersectionObserver' in window) {
        watch();
        if (topbar && 'ResizeObserver' in window) {
          let lastH = barH();
          ro = new ResizeObserver(() => { const h = barH(); if (h !== lastH) { lastH = h; watch(); } });
          ro.observe(topbar);
        }
      } else targets.forEach((c) => full.set(c, true));
      // Off screen or in a background tab: everything settles, and a pending demo waits.
      const setLive = () => {
        live = seen && !document.hidden;
        if (!live) settle();
        armDemo();
      };
      whileVisible(sxRoot, (v) => { seen = v; setLive(); });
      document.addEventListener('visibilitychange', setLive);
    }
  }

  // ── Invar 03: Live Pure-Pion packages/lg WebGL2 WASM app inside baked iPhone hardware bezel
  // Lazy-mounted 900px ahead of viewport so Hero 3D boots with zero WebGL2 contention while
  // giving host.js full idle time to prewarm all 15 shaders before the user reaches #glass.
  const phoneFrames = Array.from(document.querySelectorAll('iframe.gd-app[data-phone-src]'));
  if (phoneFrames.length) {
    let lastDark = null;
    let mounted = false;
    const syncPhoneScale = () => {
      phoneFrames.forEach((frame) => {
        const vp = frame.parentElement;
        if (!vp) return;
        const r = vp.getBoundingClientRect();
        if (r.width > 0 && r.width < 401.5) {
          frame.style.transform = `scale(${(r.width / 402).toFixed(5)}, ${(r.height / 874).toFixed(5)})`;
        } else {
          frame.style.transform = '';
        }
      });
    };
    syncPhoneScale();
    if ('ResizeObserver' in window) {
      const pro = new ResizeObserver(syncPhoneScale);
      phoneFrames.forEach((frame) => { if (frame.parentElement) pro.observe(frame.parentElement); });
    }
    const bindPhoneThemeSync = (frame) => {
      const phoneEl = frame.closest('.gd-phone');
      if (!phoneEl) return;
      let mo = null;
      const syncFromDom = () => {
        try {
          const doc = frame.contentDocument;
          if (!doc) return;
          const darkTab = doc.querySelector('[role="tab"][aria-label="Dark"]');
          if (darkTab) {
            const isDk = darkTab.getAttribute('aria-selected') === 'true';
            phoneEl.classList.toggle('is-app-dark', isDk);
            phoneEl.classList.toggle('is-app-light', !isDk);
            return;
          }
          const darkMenu = doc.querySelector('[role="menuitemcheckbox"][aria-label="Dark Appearance"]');
          if (darkMenu) {
            const isDk = darkMenu.getAttribute('aria-checked') === 'true';
            phoneEl.classList.toggle('is-app-dark', isDk);
            phoneEl.classList.toggle('is-app-light', !isDk);
          }
        } catch {}
      };
      frame.addEventListener('load', () => {
        if (mo) { mo.disconnect(); mo = null; }
        const initDk = !root.classList.contains('in-light');
        phoneEl.classList.toggle('is-app-dark', initDk);
        phoneEl.classList.toggle('is-app-light', !initDk);
        try {
          const doc = frame.contentDocument;
          if (doc && doc.body) {
            mo = new MutationObserver(syncFromDom);
            mo.observe(doc.body, { subtree: true, childList: true, attributes: true, attributeFilter: ['aria-selected', 'aria-checked'] });
          }
        } catch {}
      });
    };
    phoneFrames.forEach(bindPhoneThemeSync);
    const showPhoneShellNote = (frame) => {
      frame.dataset.phoneMissing = '1';
      frame.style.display = 'none';
      const vp = frame.closest('.gd-viewport');
      if (vp && !vp.querySelector('.gd-shell-note')) {
        const note = document.createElement('div');
        note.className = 'gd-shell-note';
        note.style.cssText = 'display:flex;flex-direction:column;align-items:center;justify-content:center;height:100%;padding:28px;text-align:center;font:500 13px/1.55 Inter,system-ui,sans-serif;color:var(--fg-2);background:var(--bg-2)';
        note.textContent = 'Shell-only build: pass --phone-dir to bundle the live packages/lg WebGL2 WASM app.';
        vp.appendChild(note);
      }
    };
    const mountOrSyncPhone = () => {
      if (!mounted) return;
      const dark = root.classList.contains('in-light') ? '0' : '1';
      if (dark === lastDark) return;
      lastDark = dark;
      const hasPhone = root.dataset.hasPhone !== '0';
      phoneFrames.forEach(async (frame) => {
        if (!hasPhone) {
          showPhoneShellNote(frame);
          return;
        }
        // Mount the live Wasm32 phone app ONCE on initial theme; on subsequent site theme toggles
        // send a live outside message via __mbhost.post so Wasm is fetched once, user state is
        // preserved, and the phone demo flips Dark/Light immediately with zero iframe reload.
        if (frame.dataset.phoneMounted === '1') {
          try {
            const cw = frame.contentWindow;
            if (cw && cw.__mbhost && typeof cw.__mbhost.post === 'function') {
              cw.__mbhost.post('site-theme', dark === '1' ? 'dark' : 'light');
            }
          } catch {}
          return;
        }
        const phoneEl = frame.closest('.gd-phone');
        if (phoneEl) {
          phoneEl.classList.toggle('is-app-dark', dark === '1');
          phoneEl.classList.toggle('is-app-light', dark !== '1');
        }
        const base = frame.dataset.phoneSrc;
        if (!frame.dataset.phoneChecked) {
          frame.dataset.phoneChecked = '1';
          try {
            const probe = await fetch(base, { method: 'HEAD' });
            if (!probe.ok) {
              showPhoneShellNote(frame);
              return;
            }
          } catch {
            showPhoneShellNote(frame);
            return;
          }
        }
        if (frame.dataset.phoneMissing === '1') return;
        frame.dataset.phoneMounted = '1';
        frame.addEventListener('load', () => {
          const syncAfterBoot = () => {
            try {
              const cw = frame.contentWindow;
              if (cw && cw.__mbhost && typeof cw.__mbhost.post === 'function') {
                const curDark = root.classList.contains('in-light') ? 'light' : 'dark';
                cw.__mbhost.post('site-theme', curDark);
              }
            } catch {}
          };
          try {
            const cw = frame.contentWindow;
            if (cw) {
              cw.addEventListener('invar:boot', (ev) => {
                if (ev && ev.detail && ev.detail.phase === 'ready') syncAfterBoot();
              });
              if (cw.__invarReady) syncAfterBoot();
            }
          } catch {}
        }, { once: true });
        frame.src = `${base}?dark=${dark}`;
      });
    };
    const activatePhone = () => {
      if (mounted) return;
      mounted = true;
      mountOrSyncPhone();
    };
    const glassSec = document.getElementById('glass') || phoneFrames[0];
    if (isSnap || location.hash === '#glass' || !('IntersectionObserver' in window)) {
      activatePhone();
    } else {
      const pio = new IntersectionObserver((es) => {
        if (es.some((e) => e.isIntersecting)) { pio.disconnect(); activatePhone(); }
      }, { rootMargin: '900px 0px' });
      pio.observe(glassSec);
    }
    themeHooks.push(mountOrSyncPhone);
  }

  // ── Invar 05: drag to compare two real frames (single gentle 1.8s intro sweep, then 0% idle GPU/CPU)
  document.querySelectorAll('.cmp').forEach((cmp) => {
    let touched = false, raf = 0;
    const setX = (clientX) => {
      const r = cmp.getBoundingClientRect();
      cmp.style.setProperty('--x', `${(clamp01((clientX - r.left) / r.width) * 100).toFixed(2)}%`);
    };
    cmp.addEventListener('pointerdown', (e) => { touched = true; cancelAnimationFrame(raf); try { cmp.setPointerCapture(e.pointerId); } catch {} setX(e.clientX); });
    cmp.addEventListener('pointermove', (e) => {
      if (e.pointerType === 'mouse' || e.buttons) { touched = true; cancelAnimationFrame(raf); setX(e.clientX); }
    });
    if (isSnap) return;
    onceVisible(cmp, () => {
      if (touched) return;
      const t0 = performance.now();
      const dur = 1800;
      const sweep = (now) => {
        raf = 0;
        if (touched) return;
        const u = clamp01((now - t0) / dur);
        const x = 50 + Math.sin(u * Math.PI * 2) * (1 - u) * 24;
        cmp.style.setProperty('--x', `${x.toFixed(2)}%`);
        if (u < 1) raf = requestAnimationFrame(sweep);
        else cmp.style.setProperty('--x', '50%');
      };
      raf = requestAnimationFrame(sweep);
    }, 0.35);
  });

  // ── Marquees & decorative loops: pause completely whenever offscreen (0% idle CPU/GPU)
  document.querySelectorAll('.mq-row').forEach((row) => {
    const n = row.children.length;
    row.insertAdjacentHTML('beforeend', row.innerHTML);
    Array.from(row.children).slice(n).forEach((c) => c.setAttribute('aria-hidden', 'true'));
    row.style.setProperty('--dur', `${Math.max(60, n * 2.6)}s`);
  });
  if (!isSnap) {
    document.querySelectorAll('.mq').forEach((el) => {
      whileVisible(el, (v) => el.classList.toggle('is-live', v));
    });
  }

  // ── Scroll-triggered reveals
  const reveals = Array.from(document.querySelectorAll('.reveal'));
  if (isSnap || !('IntersectionObserver' in window)) {
    reveals.forEach((el) => el.classList.add('is-in'));
  } else {
    const io = new IntersectionObserver((entries) => {
      for (const e of entries) if (e.isIntersecting) { e.target.classList.add('is-in'); io.unobserve(e.target); }
    }, { rootMargin: '0px 0px -8% 0px', threshold: 0.06 });
    reveals.forEach((el) => io.observe(el));
  }

  // ── Primary nav: mark the section under the reading line (sections without a nav entry mark nothing)
  const spyLinks = new Map();
  document.querySelectorAll('.nav-links a[href^="#"]').forEach((a) => {
    const sec = document.getElementById(a.getAttribute('href').slice(1));
    if (sec) spyLinks.set(sec, a);
  });
  if (spyLinks.size && 'IntersectionObserver' in window && !isSnap) {
    const stops = Array.from(document.querySelectorAll('main > section, .mid > section'));
    const live = new Set();
    const spy = new IntersectionObserver((es) => {
      for (const e of es) { if (e.isIntersecting) live.add(e.target); else live.delete(e.target); }
      let cur = null;
      for (const sec of stops) if (live.has(sec)) cur = sec;
      spyLinks.forEach((a, sec) => {
        const on = sec === cur;
        a.classList.toggle('is-current', on);
        if (on) a.setAttribute('aria-current', 'location'); else a.removeAttribute('aria-current');
      });
    }, { rootMargin: '-42% 0px -57% 0px' });
    stops.forEach((sec) => spy.observe(sec));
  }

  // ── Scroll choreography (rAF-coalesced, zero layout reads during scroll)
  const heroEl = document.getElementById('top');
  const progressEl = document.querySelector('.topbar-progress');
  let lastY = -1, scrollRaf = 0, cachedMaxS = 1;
  const refreshDocH = () => { cachedMaxS = Math.max(1, root.scrollHeight - (window.innerHeight || 900)); };
  const updateScrollChoreo = () => {
    scrollRaf = 0;
    const sy = window.scrollY;
    if (Math.abs(sy - lastY) < 0.5) return;
    lastY = sy;
    const vh = window.innerHeight || 900;
    root.classList.toggle('is-scrolled', sy > 24);
    if (progressEl) progressEl.style.setProperty('--scroll-p', clamp01(sy / cachedMaxS).toFixed(4));
    if (heroEl && sy < vh * 1.2) heroEl.style.setProperty('--hero-p', clamp01(sy / (vh * 0.9)).toFixed(3));
  };
  const scheduleScroll = () => { if (!scrollRaf) scrollRaf = requestAnimationFrame(updateScrollChoreo); };
  window.addEventListener('scroll', scheduleScroll, { passive: true });
  window.addEventListener('resize', () => { refreshDocH(); lastY = -1; scheduleScroll(); }, { passive: true });
  refreshDocH();
  updateScrollChoreo();

  // ── Backdrop. Phones and narrow windows show the pre-rendered studio plates and never download the WebGL
  // sculpture module; everything else mounts the live 3D backdrop (locked v18 obsidian sculpture + v24 lensing).
  // The inline boot script in <head> already made this choice before first paint; the same test runs here
  // only when that script did not.
  const bootChoice = root.dataset.backdrop;
  const coarse = Boolean(window.matchMedia && window.matchMedia('(pointer: coarse)').matches) || /Android|iPhone|iPad|iPod|Mobile/i.test(navigator.userAgent);
  const usePlates = bootChoice ? bootChoice === 'plates' : (qs.get('plate') !== '1' && (coarse || window.innerWidth <= 900));
  const canvas = document.getElementById('bg-canvas');
  const mountWebgl = async () => {
    if (!canvas) return;
    const { mountSculptureBackdrop } = await import('./sculpture-hero.mjs');
    const mountedLight = currentLightUI;
    const ctrl = await mountSculptureBackdrop({
      canvas,
      sculpture,
      wasmUrl: './assets/brand_rt.wasm',
      initialTheme: mountedLight ? 'daylight' : 'dark',
      onScrollFrame: () => updateScrollChoreo(),
      onReady: ({ firstFrameMs, sizeKB, wasmActive, mode }) => { window.__siteReady = { brandKey, firstFrameMs, sizeKB, wasmActive, mode }; },
    });
    backdropCtrl = ctrl;
    // The theme may have been switched while the module and its Wasm were still loading.
    if (currentLightUI !== mountedLight) ctrl.setTheme(currentLightUI ? 'daylight' : 'dark');
  };
  if (usePlates) {
    const t0 = performance.now();
    root.classList.add('is-mobile-plates');
    const plateEls = Array.from(document.querySelectorAll('.mobile-plate-img'));
    let scheduled = false;
    const drift = () => {
      scheduled = false;
      if (reducedMotion) return;
      const vh = window.innerHeight || 844;
      for (const img of plateEls) {
        const r = img.parentElement.getBoundingClientRect();
        const p = Math.max(-1, Math.min(1, (r.top + r.height * 0.5 - vh * 0.5) / vh));
        img.style.transform = `translate3d(0, ${(p * -14).toFixed(1)}px, 0) scale(${(1.03 - Math.abs(p) * 0.03).toFixed(3)})`;
      }
    };
    const scheduleDrift = () => { if (!scheduled) { scheduled = true; requestAnimationFrame(drift); } };
    window.addEventListener('scroll', scheduleDrift, { passive: true });
    window.addEventListener('resize', scheduleDrift, { passive: true });
    drift();
    // A plate that was display:none has no box until its polarity is shown: place it when the theme changes.
    backdropCtrl = { setTheme() { drift(); } };
    window.__siteReady = { brandKey, firstFrameMs: Math.round(performance.now() - t0), sizeKB: '0.0', wasmActive: false, mode: 'mobile-plates' };
    // A desktop window that merely started narrow: once it is widened past the breakpoint the plates give way
    // to the live backdrop (their <picture> sources go blank there), instead of leaving the hero empty.
    if (!coarse) {
      const widen = () => {
        if (window.innerWidth <= 900) return;
        window.removeEventListener('resize', widen);
        window.removeEventListener('scroll', scheduleDrift);
        window.removeEventListener('resize', scheduleDrift);
        root.classList.remove('is-mobile-plates');
        root.dataset.backdrop = 'webgl';
        mountWebgl();
      };
      window.addEventListener('resize', widen, { passive: true });
    }
  } else {
    await mountWebgl();
  }
}
