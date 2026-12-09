import { mountSculptureBackdrop } from './sculpture-hero.mjs';

// Official Invar site controller: bilingual copy, Dark/Light polarity, interactive Signals vs VDOM,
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
  if (themeBtn) {
    const order = ['auto', 'dark', 'daylight'];
    themeBtn.addEventListener('click', () => applyThemeMode(order[(order.indexOf(themeMode) + 1) % order.length], true));
  }

  // ── Copy buttons
  document.querySelectorAll('[data-copy]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      try { await navigator.clipboard.writeText(btn.dataset.copy); } catch {}
      const tag = btn.querySelector('.copy-tag');
      if (!tag) return;
      tag.textContent = lang === 'zh' ? '已复制' : 'Copied';
      setTimeout(() => { tag.textContent = lang === 'zh' ? tag.dataset.zh : tag.dataset.en; }, 1400);
    });
  });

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
    const activate = (id) => {
      active = id;
      const m = META[id];
      pills.forEach((b) => b.classList.toggle('is-on', b.dataset.shotTab === id));
      shots.forEach((img) => img.classList.toggle('is-on', img.dataset.shotId === id));
      showFrame.style.setProperty('--ar', m.ar);
      capEl.textContent = lang === 'zh' ? m.zh : m.en;
      linkEl.href = m.href;
      linkEl.textContent = m.link;
    };
    pills.forEach((b) => b.addEventListener('click', () => activate(b.dataset.shotTab)));
    langHooks.push(() => activate(active));
    activate('arc');
  }

  // ── Invar 02: one state change, two architectures. Counts are read from the mock's own DOM.
  const sigRoot = document.getElementById('signals-vs-vdom');
  if (sigRoot) {
    const values = [12, 48, 7, 96, 31, 5, 64, 20];
    const mockHtml = () => `<div class="ui-head" data-c><i class="ui-pill" data-c></i><i class="ui-pill" data-c></i><i class="ui-pill" data-c></i></div>
      <div class="ui-side" data-c>${'<i class="ui-row" data-c></i>'.repeat(4)}</div>
      <div class="ui-main" data-c>${values.map((v, i) => `<div class="ui-tile" data-c data-tile="${i}"><i class="ui-lbl" data-c></i><b class="ui-val num" data-c>${v}</b></div>`).join('')}</div>`;
    const panels = ['vdom', 'invar'].map((kind) => {
      const el = sigRoot.querySelector(`[data-sig="${kind}"]`);
      const mock = el.querySelector('.ui-mock');
      mock.setAttribute('data-c', '');
      mock.innerHTML = mockHtml();
      const nodes = [mock, ...mock.querySelectorAll('[data-c]')];
      const meter = el.querySelector('.sig-meter');
      meter.innerHTML = '<i></i>'.repeat(nodes.length);
      return { kind, el, mock, nodes, ticks: Array.from(meter.children), count: el.querySelector('[data-sig-count]'), timers: [] };
    });
    sigRoot.querySelectorAll('[data-sig-total]').forEach((el) => { el.textContent = String(panels[0].nodes.length); });
    const [vd, iv] = panels;
    const valEl = (p, i) => p.mock.querySelector(`[data-tile="${i}"] .ui-val`);
    const clearTimers = (p) => { p.timers.forEach(clearTimeout); p.timers = []; };
    const pulse = (i, frozen) => {
      values[i] += 1;
      // Invar: the signal writes one retained node. Nothing else runs.
      clearTimers(iv);
      iv.mock.querySelectorAll('.is-write').forEach((n) => n.classList.remove('is-write'));
      const target = valEl(iv, i);
      target.textContent = String(values[i]);
      target.classList.add('is-write');
      iv.ticks.forEach((t, k) => t.classList.toggle('is-lit', k === 0));
      iv.count.textContent = '1';
      if (!frozen) iv.timers.push(setTimeout(() => target.classList.remove('is-write'), 900));
      // Virtual DOM: the owning component re-runs, the whole tree is rebuilt and diffed, then one patch lands.
      clearTimers(vd);
      vd.nodes.forEach((n) => n.classList.remove('is-run'));
      vd.ticks.forEach((t) => t.classList.remove('is-lit'));
      if (frozen) {
        vd.nodes.forEach((n) => n.classList.add('is-run'));
        vd.ticks.forEach((t) => t.classList.add('is-lit'));
        vd.count.textContent = String(vd.nodes.length);
        valEl(vd, i).textContent = String(values[i]);
        return;
      }
      vd.count.textContent = '0';
      vd.nodes.forEach((n, k) => {
        vd.timers.push(setTimeout(() => {
          n.classList.add('is-run');
          vd.ticks[k].classList.add('is-lit');
          vd.count.textContent = String(k + 1);
          vd.timers.push(setTimeout(() => n.classList.remove('is-run'), 520));
        }, k * 20));
      });
      vd.timers.push(setTimeout(() => { valEl(vd, i).textContent = String(values[i]); }, vd.nodes.length * 20));
    };
    let lastTouch = -1e9, visible = false, auto = 0;
    panels.forEach((p) => p.mock.addEventListener('click', (e) => {
      const tile = e.target.closest('[data-tile]');
      if (!tile) return;
      lastTouch = performance.now();
      pulse(Number(tile.dataset.tile), false);
    }));
    if (isSnap) pulse(5, true);
    else {
      whileVisible(sigRoot, (v) => { visible = v; });
      setInterval(() => {
        if (!visible || document.hidden || performance.now() - lastTouch < 7000) return;
        auto = (auto + 3) % values.length;
        pulse(auto, false);
      }, 2600);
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

  // ── Persistent 3D backdrop (locked v18 obsidian sculpture + v24 lensing)
  const canvas = document.getElementById('bg-canvas');
  if (canvas) {
    backdropCtrl = await mountSculptureBackdrop({
      canvas,
      sculpture,
      wasmUrl: './assets/brand_rt.wasm',
      initialTheme: currentLightUI ? 'daylight' : 'dark',
      onScrollFrame: () => updateScrollChoreo(),
      onReady: ({ firstFrameMs, sizeKB, wasmActive, mode }) => { window.__siteReady = { brandKey, firstFrameMs, sizeKB, wasmActive, mode }; },
    });
  }
}
