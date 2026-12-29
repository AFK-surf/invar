#!/usr/bin/env node
/**
 * Compile and link all WebGL2 shader variants from web/host.js in a real
 * Headless Chromium WebGL2 context (zero external npm dependencies).
 *
 * Usage:
 *   node scripts/check-web-shaders.mjs [--json] [--workers=1]
 *   CHROME_BIN=/path/to/chrome-headless-shell node scripts/check-web-shaders.mjs
 */

import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..');
const HOST_JS_PATH = path.join(REPO_ROOT, 'web', 'host.js');
const HOST_WEBGPU_JS_PATH = path.join(REPO_ROOT, 'web', 'host_webgpu.js');

const ONE_KINDS = [-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 16, 18, 20, 21];
const POST_MODES = [1, 2, 3, 4, 5, 6, 7, 8];
const JSON_MODE = process.argv.includes('--json');

function isExecutable(p) {
  if (!p) return false;
  try {
    fs.accessSync(p, fs.constants.X_OK);
    return fs.statSync(p).isFile();
  } catch {
    return false;
  }
}

function findInPlaywrightCache(cacheDir) {
  if (!fs.existsSync(cacheDir)) return null;
  let entries;
  try {
    entries = fs.readdirSync(cacheDir);
  } catch {
    return null;
  }
  const sortDesc = (a, b) => b.localeCompare(a, undefined, { numeric: true });
  const shellDirs = entries.filter((e) => e.startsWith('chromium_headless_shell-')).sort(sortDesc);
  const fullDirs = entries.filter((e) => /^chromium-\d+/.test(e)).sort(sortDesc);

  const candidates = [];
  for (const dir of shellDirs) {
    const base = path.join(cacheDir, dir);
    candidates.push(
      path.join(base, 'chrome-headless-shell-mac-arm64', 'chrome-headless-shell'),
      path.join(base, 'chrome-headless-shell-mac-x64', 'chrome-headless-shell'),
      path.join(base, 'chrome-headless-shell-linux64', 'chrome-headless-shell'),
      path.join(base, 'chrome-linux', 'headless_shell'),
    );
  }
  for (const dir of fullDirs) {
    const base = path.join(cacheDir, dir);
    candidates.push(
      path.join(base, 'chrome-mac-arm64', 'Google Chrome for Testing.app', 'Contents', 'MacOS', 'Google Chrome for Testing'),
      path.join(base, 'chrome-mac', 'Chromium.app', 'Contents', 'MacOS', 'Chromium'),
      path.join(base, 'chrome-linux', 'chrome'),
      path.join(base, 'chrome-linux64', 'chrome'),
    );
  }
  for (const c of candidates) {
    if (isExecutable(c)) return c;
  }
  return null;
}

function findChromeBinary() {
  if (process.env.CHROME_BIN) {
    if (isExecutable(process.env.CHROME_BIN)) return process.env.CHROME_BIN;
    throw new Error(`CHROME_BIN is not executable: ${process.env.CHROME_BIN}`);
  }
  const home = os.homedir();
  const cacheDirs = [
    path.join(home, 'Library', 'Caches', 'ms-playwright'),
    path.join(home, '.cache', 'ms-playwright'),
  ];
  for (const dir of cacheDirs) {
    const found = findInPlaywrightCache(dir);
    if (found) return found;
  }
  const sysCandidates = [
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    '/Applications/Chromium.app/Contents/MacOS/Chromium',
  ];
  for (const c of sysCandidates) {
    if (isExecutable(c)) return c;
  }
  for (const name of ['google-chrome', 'chromium', 'chromium-browser', 'chrome-headless-shell']) {
    const res = spawnSync('which', [name], { encoding: 'utf8' });
    if (res.status === 0) {
      const p = res.stdout.trim();
      if (isExecutable(p)) return p;
    }
  }
  throw new Error('No Chromium/Chrome binary found. Set CHROME_BIN to a valid executable.');
}

function extractShaders(hostJsPath, atlasSide) {
  const src = fs.readFileSync(hostJsPath, 'utf8');
  const atlasMatch = src.match(/const\s+ATLAS\s*=\s*\d+\s*;/);
  if (!atlasMatch) throw new Error('Could not locate ATLAS constant in web/host.js');
  // (a page side of its own: the atlas pages' draw check below, on a page small enough to fill by hand)
  if (atlasSide) atlasMatch[0] = `const ATLAS = ${atlasSide};`;

  const startIdx = src.indexOf('const VS = `#version 300 es');
  if (startIdx < 0) throw new Error('Could not locate VS shader in web/host.js');

  // (the shaders end where the code that compiles them starts)
  const endIdx = src.indexOf('function compileRaw(', startIdx);
  if (endIdx < 0) throw new Error('Could not locate end of shader declarations in web/host.js');

  const cStart = src.indexOf('const CUSTOM_VS = `#version 300 es');
  const cEnd = cStart >= 0 ? src.indexOf('function buildCustomShader(', cStart) : -1;
  if (cStart < 0 || cEnd < 0) throw new Error('Could not locate CUSTOM_VS/CUSTOM_FS_PRE/CUSTOM_FS_SUF in web/host.js');

  const slStart = src.indexOf('const STREAM_LAYER_GL2_VS = `#version 300 es');
  const slEnd = slStart >= 0 ? src.indexOf('function attachStreamLayerCanvasListeners(', slStart) : -1;
  if (slStart < 0 || slEnd < 0) throw new Error('Could not locate STREAM_LAYER_GL2_VS/STREAM_LAYER_GL2_FS in web/host.js');

  const liquidKinds = src.match(/const MB_KIND_LIQUID_\w+ = \d+;/g);
  const snippet = `${liquidKinds.join('\n')}\n${atlasMatch[0]}\n${src.slice(startIdx, endIdx)}\n${src.slice(cStart, cEnd)}\n${src.slice(slStart, slEnd)}\nreturn { VS, VS_AD, fragmentSource, vertexFor: (kind) => vertexSource(vertexKind(kind)), CORNERS, CONTAINED_GLSL, FS, FS_FLAT, FS_RECT, PVS, PFS, AD_FS, VEIL_FS, CUSTOM_VS, CUSTOM_FS_PRE, CUSTOM_FS_SUF, STREAM_LAYER_GL2_VS, STREAM_LAYER_GL2_FS };`;
  const shaders = new Function(snippet)();
  for (const key of ['VS', 'VS_AD', 'CORNERS', 'CONTAINED_GLSL', 'FS', 'FS_FLAT', 'FS_RECT', 'PVS', 'PFS', 'AD_FS', 'VEIL_FS', 'CUSTOM_VS', 'CUSTOM_FS_PRE', 'CUSTOM_FS_SUF', 'STREAM_LAYER_GL2_VS', 'STREAM_LAYER_GL2_FS']) {
    if (typeof shaders[key] !== 'string' || !shaders[key].length) {
      throw new Error(`Extracted shader ${key} is empty or invalid`);
    }
  }
  return shaders;
}

function buildTestPrograms(shaders) {
  const fsHeader = '#version 300 es\n';
  if (!shaders.FS.startsWith(fsHeader)) {
    throw new Error('FS does not start with #version 300 es');
  }
  const programs = [];
  for (const kind of ONE_KINDS) {
    programs.push({
      name: `FS(ONE_KIND=${kind})`,
      vs: shaders.vertexFor(kind),
      fs: shaders.fragmentSource(kind, false),
    });
  }
  for (const kind of [1, 16]) {
    programs.push({
      name: `FS(ONE_KIND=${kind},PLAIN)`,
      vs: shaders.VS,
      fs: shaders.fragmentSource(kind, true),
    });
  }
  // Read the actual decoded kind before shading. Rounding 6.25 to 6 would still
  // select the same liquid program but lose the adaptive slot.
  const liquid = shaders.fragmentSource(13, false);
  const probe = liquid.replace('shade(p, fade_r, cover);',
    'o = vec4(v_p.y == 6.25 ? 1.0 : 0.0, v_p.y == 6.0 ? 1.0 : 0.0, fade_mask / 15.0, 1.0);');
  if (probe === liquid) throw new Error('Missing liquid shade call');
  programs.push({ name: 'liquid fade flags', vs: shaders.vertexFor(13), fs: probe });
  const pfsTail = shaders.PFS.slice(fsHeader.length);
  for (const mode of POST_MODES) {
    programs.push({
      name: `PFS(POST_MODE=${mode})`,
      vs: shaders.PVS,
      fs: `${fsHeader}#define POST_MODE ${mode}\n${pfsTail}`,
    });
  }
  programs.push(
    { name: 'FS_FLAT', vs: shaders.VS, fs: shaders.FS_FLAT },
    { name: 'FS_RECT', vs: shaders.VS, fs: shaders.FS_RECT },
    { name: 'PFS', vs: shaders.PVS, fs: shaders.PFS },
    { name: 'AD_FS', vs: shaders.PVS, fs: shaders.AD_FS },
    { name: 'VEIL_FS', vs: shaders.PVS, fs: shaders.VEIL_FS },
    { name: 'CUSTOM_SHADER_INIT', vs: shaders.CUSTOM_VS, fs: shaders.CUSTOM_FS_PRE + 'vec4 invar_frag(vec2 uv) {\n  return vec4(-0.5, 0.25, uv.x, uv.y);\n}\n' + shaders.CUSTOM_FS_SUF },
    { name: 'CUSTOM_SHADER_STEP', vs: shaders.CUSTOM_VS, fs: shaders.CUSTOM_FS_PRE + 'vec4 invar_frag(vec2 uv) {\n  vec4 p = invar_tex0(uv);\n  float g = uv.y < 0.5 ? (p.g + invar_u(0).x) : p.a;\n  return vec4(p.r + 1.0, g, p.b, 1.0);\n}\n' + shaders.CUSTOM_FS_SUF },
    { name: 'STREAM_LAYER_GL2', vs: shaders.STREAM_LAYER_GL2_VS, fs: shaders.STREAM_LAYER_GL2_FS },
  );
  return programs;
}

function buildHtmlPage(programs) {
  const plainClip = fs.readFileSync(HOST_JS_PATH, 'utf8').match(/  function plainClip\([\s\S]*?\n  }/);
  if (!plainClip) throw new Error('Cannot locate plainClip in web/host.js');
  const payload = JSON.stringify(programs).replace(/<\//g, '<\\/');
  return `<!doctype html>
<html>
<head><meta charset="utf-8"><title>WebGL2 Shader Check</title></head>
<body>
<canvas id="shader_c" width="16" height="16"></canvas>
<canvas id="c" style="position:fixed;left:0;top:0;width:64px;height:64px"></canvas>
<textarea id="ime"></textarea>
<script src="/host.js"></script>
<script>
(async () => {
  const part = new URLSearchParams(location.search).get('part');
  const post = result => fetch('/result' + location.search, { method: 'POST', body: JSON.stringify(result) });
  if (part === 'host') {
    await post(await checkHost());
    return;
  }
  const parallel = ${process.platform === 'linux' && os.availableParallelism() >= 4 && !process.argv.includes('--workers=1')};
  const compactOnly = part === 'compact';
  // Four browsers in parallel, or one for all: main (every other program), compact (their compact variants, compared in
  // main), liquid (the glass programs and their compact variants, compared there) and host.
  const alone = !parallel || part === 'liquid';
  const drawsGlass = alone;
  const drawsPlain = part !== 'liquid';
  const drawsMain = drawsPlain && !compactOnly;
  const isGlass = name => /ONE_KIND=(5|6|13|20|21)[,)]/.test(name) || name === 'AD_FS';
  ${createContextLossTracker.toString()}
  ${probeGpuReadbackAlive.toString()}
  const programs = ${payload};
  const pixels = [];
  const pending = [];
  // Keep the full fallback with V18 so SwiftShader only has to compile its expensive draw pipeline once.
  const total = programs.length + 4;
  const order = new Map(programs.map((p, i) => [p.name, i]));
  if (parallel) {
    // (the adaptive ink's program too, which the liquid part draws with: main says how it compiled)
    const mine = part === 'liquid' ? p => isGlass(p.name) || p.name === 'FS(ONE_KIND=10)'
      : p => !isGlass(p.name) && p.name.endsWith(' compact') === compactOnly;
    programs.splice(0, programs.length, ...programs.filter(mine));
  }
  const canUsePlain = (f32in, sc) => {
    // (its clip's rect its rounded rect too where it has none of its own: withRclip)
    const f32 = Float32Array.from(f32in);
    if ((f32[24] > 0 || f32[25] > 0 || f32[26] > 0 || f32[27] > 0) && !f32[60] && !f32[61] && !f32[62] && !f32[63]) f32.set(f32.subarray(16, 20), 60);
    ${plainClip[0]}
    return plainClip(0, sc);
  };
  const canvas = document.getElementById('shader_c');
  const gl = canvas.getContext('webgl2', { premultipliedAlpha: true, antialias: false, alpha: true });
  const glTracker = createContextLossTracker(canvas, gl, 'main');
  let rawReadPixels = null;
  let report;
  if (!gl) {
    report = { ok: false, error: 'WebGL2 context unavailable', passed: 0, total: programs.length, results: [] };
  } else try {
    rawReadPixels = gl.readPixels.bind(gl);
    gl.readPixels = (...args) => {
      glTracker.assertAlive();
      const out = rawReadPixels(...args);
      glTracker.assertAlive();
      return out;
    };
    glTracker.setStage('compile/link');
    // Some linkers count gl_FragCoord against the 15-vector minimum. Keep extra
    // slots live on larger implementations, even when a draw never takes this branch.
    const maxVaryings = gl.getParameter(gl.MAX_VARYING_VECTORS);
    const extra = Math.min(256, Math.max(0, maxVaryings - 15));
    if (drawsMain) for (const kind of [0, 4, 10, -1]) {
      const original = programs.find(p => p.name === 'FS(ONE_KIND=' + kind + ')');
      let { vs, fs } = original;
      if (extra) {
        const main = 'void main() {';
        const slots = 'vec4 slots[' + extra + '];\\n' + main;
        const loop = 'for (int i = 0; i < ' + extra + '; ++i) ';
        // (written once the instance is fetched from u_inst: a_p and a_rect what it holds there)
        const fetched = 'int vid = int(a_quad.z + 0.5);';
        vs = vs.replace(main, 'flat out vec4 slots[' + extra + '];\\n' + main)
          .replace(fetched, fetched + loop + 'slots[i] = a_p + float(i) * a_rect;');
        fs = fs.replace(main, 'flat in ' + slots + 'if (u_top < -2.0) { o = vec4(0.0); ' +
          loop + 'o += slots[i]; return; }');
        if (vs === original.vs || fs === original.fs) throw new Error('Missing varying probe entry point');
      }
      programs.push({ name: original.name + ' varying budget (' + extra + ' reserved of ' + maxVaryings + ')', vs, fs });
    }

    // Start both independent contexts before the first compile. The full
    // draws never wait on the compact readbacks until all vectors finish.
    const remote = path => fetch(path).then(r => r.json());
    const delegate = parallel && part === 'main';
    const compactResult = delegate && remote('/compact-check');
    const liquidResult = delegate && remote('/liquid-check');
    const hostResult = delegate && remote('/host-check');
    const results = [];
    const compiledProgs = new Map();
    let passed = 0;
    // Submit all shader compiles, then all program links, before reading status/logs so
    // ANGLE/Metal and SwiftShader can compile in parallel instead of stalling per shader.
    const pendingPrograms = programs.map((item) => {
      const vs = gl.createShader(gl.VERTEX_SHADER);
      gl.shaderSource(vs, item.vs);
      gl.compileShader(vs);

      const fs = gl.createShader(gl.FRAGMENT_SHADER);
      gl.shaderSource(fs, item.fs);
      gl.compileShader(fs);

      return { item, vs, fs, prog: gl.createProgram() };
    });
    for (const entry of pendingPrograms) {
      gl.attachShader(entry.prog, entry.vs);
      gl.attachShader(entry.prog, entry.fs);
      gl.linkProgram(entry.prog);
    }
    for (const { item, vs, fs, prog } of pendingPrograms) {
      const vsOk = !!gl.getShaderParameter(vs, gl.COMPILE_STATUS);
      const vsLog = vsOk ? '' : (gl.getShaderInfoLog(vs) || 'VS compile failed');

      const fsOk = !!gl.getShaderParameter(fs, gl.COMPILE_STATUS);
      const fsLog = fsOk ? '' : (gl.getShaderInfoLog(fs) || 'FS compile failed');

      const linkOk = !!gl.getProgramParameter(prog, gl.LINK_STATUS);
      const linkLog = linkOk ? '' : (gl.getProgramInfoLog(prog) || 'Program link failed');

      const ok = vsOk && fsOk && linkOk;
      if (ok) {
        passed++;
        compiledProgs.set(item.name, prog);
      } else {
        gl.deleteProgram(prog);
      }
      results.push({
        name: item.name,
        ok,
        vsOk,
        fsOk,
        linkOk,
        error: [vsLog && ('VS: ' + vsLog), fsLog && ('FS: ' + fsLog), linkLog && ('LINK: ' + linkLog)].filter(Boolean).join('\\n').trim(),
      });
      gl.deleteShader(vs);
      gl.deleteShader(fs);
    }

    // Vertex attribute budget: every program within what WebGL2 / GLES 3.0 promise (MAX_VERTEX_ATTRIBS 16, gl_VertexID
    // and gl_InstanceID counted against it by some drivers), held to half of it, each attribute below location 14.
    glTracker.assertAlive();
    glTracker.setStage('attrib-budget');
    const attribChecks = [];
    for (const item of programs) {
      const p = compiledProgs.get(item.name);
      if (!p) continue;
      // (ANGLE lists gl_VertexID / gl_InstanceID among the active attributes: counted below from the source instead)
      const listed = gl.getProgramParameter(p, gl.ACTIVE_ATTRIBUTES) | 0;
      let n = 0, maxLoc = -1;
      for (let i = 0; i < listed; i++) {
        const info = gl.getActiveAttrib(p, i);
        if (!info || info.name.startsWith('gl_')) continue;
        n++;
        maxLoc = Math.max(maxLoc, gl.getAttribLocation(p, info.name));
      }
      const usesVid = /\\bgl_VertexID\\b/.test(item.vs) ? 1 : 0;
      const usesIid = /\\bgl_InstanceID\\b/.test(item.vs) ? 1 : 0;
      const total = n + usesVid + usesIid;
      const ok = total <= 16 && total <= 8 && maxLoc < 14;
      attribChecks.push({ name: 'attrib budget: ' + item.name, ok, active: n, vertexId: usesVid, instanceId: usesIid, total, maxLoc });
    }
    let attribPassed = attribChecks.filter((c) => c.ok).length;

    // Each instance's 64 numbers 16 RGBA32F texels of u_inst (unit 7 here) at row 0, as host.js's frameUpload writes
    // them; the quad's six vertices (corner, vertex) the one attribute, location 0, in every vertex array drawn with.
    const QUAD = new Float32Array([0, 0, 0, 1, 0, 1, 0, 1, 2, 0, 1, 3, 1, 0, 4, 1, 1, 5]);
    const quadBuf = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
    gl.bufferData(gl.ARRAY_BUFFER, QUAD, gl.STATIC_DRAW);
    const bindQuad = () => {
      gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
      gl.enableVertexAttribArray(0);
      gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 12, 0);
      gl.vertexAttribDivisor(0, 0);
    };
    gl.bindVertexArray(null);
    bindQuad();
    const instT = gl.createTexture();
    gl.activeTexture(gl.TEXTURE7);
    gl.bindTexture(gl.TEXTURE_2D, instT);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA32F, 1024, 4);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.activeTexture(gl.TEXTURE0);
    // (the instances of data written from the first: whole rows of 64, then the rest of one)
    const upInst = (data) => {
      const m = Math.floor(data.length / 64), full = m >> 6, rem = m & 63;
      const was = gl.getParameter(gl.ACTIVE_TEXTURE);
      gl.activeTexture(gl.TEXTURE7);
      if (full > 0) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 1024, full, gl.RGBA, gl.FLOAT, data, 0);
      if (rem > 0) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, full, rem * 16, 1, gl.RGBA, gl.FLOAT, data, full * 4096);
      gl.activeTexture(was);
    };
    // (what gl.vertexAttrib4f gave a constant attribute: an instance of its own, each vec4 (0, 0, 0, 1) till set)
    const cInst = new Float32Array(64);
    for (let i = 0; i < 16; i++) cInst[i * 4 + 3] = 1;
    const va4 = (i, a, b, c, d) => {
      cInst[i * 4] = a; cInst[i * 4 + 1] = b; cInst[i * 4 + 2] = c; cInst[i * 4 + 3] = d;
      upInst(cInst);
    };
    {
      const was = gl.getParameter(gl.CURRENT_PROGRAM);
      for (const p of compiledProgs.values()) {
        const ui = gl.getUniformLocation(p, 'u_inst');
        if (!ui) continue;
        gl.useProgram(p);
        gl.uniform1i(ui, 7);
        const ub = gl.getUniformLocation(p, 'u_base_inst');
        if (ub) gl.uniform1i(ub, 0);
      }
      gl.useProgram(was);
    }

    // Real WebGL2 draw & gl.readPixels smoke tests (same 16x16 WebGL2 context)
    const drawChecks = [];
    let drawPassed = 0;
    if (passed === programs.length) {
      const INST = 64;
      const W = 16, H = 16;
      const linkProg = (name) => {
        const cached = compiledProgs.get(name);
        if (!cached) throw new Error('Missing precompiled WebGL2 program: ' + name);
        return cached;
      };
      const makeTex1x1 = (rgba) => {
        const t = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, t);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(rgba));
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        return t;
      };
      const vao = gl.createVertexArray();
      gl.bindVertexArray(vao);
      // An instance whose clip (16..19) has rounded corners (24..27) but no rounded rect of its own (60..63): that
      // clip's rect its rounded rect too, as an instance written before 60..63 carried one was cut.
      const withRclip = (inst) => {
        if (inst.length >= 64 && (inst[24] > 0 || inst[25] > 0 || inst[26] > 0 || inst[27] > 0) &&
            inst[60] === 0 && inst[61] === 0 && inst[62] === 0 && inst[63] === 0) {
          const out = Float32Array.from(inst);
          out.set(inst.subarray(16, 20), 60);
          return out;
        }
        return inst;
      };
      // (the quad's vertices the one attribute; an instance's 64 numbers written to u_inst's texels: upInst)
      bindQuad();
      const whiteTex = makeTex1x1([255, 255, 255, 255]);
      const bdBlueTex = makeTex1x1([64, 160, 224, 255]);
      const bdRedTex = makeTex1x1([224, 64, 64, 255]);
      gl.viewport(0, 0, W, H);
      gl.enable(gl.BLEND);
      gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);

      const readPx = (x, yTop) => {
        const px = new Uint8Array(4);
        gl.readPixels(x, H - 1 - yTop, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
        return [px[0], px[1], px[2], px[3]];
      };
      const near = (a, b, tol = 2) =>
        Math.abs(a[0] - b[0]) <= tol &&
        Math.abs(a[1] - b[1]) <= tol &&
        Math.abs(a[2] - b[2]) <= tol &&
        Math.abs(a[3] - b[3]) <= tol;

      const drainErr = () => {
        glTracker.assertAlive();
        const errs = [];
        let e;
        while ((e = gl.getError()) !== gl.NO_ERROR) {
          if (e === gl.CONTEXT_LOST_WEBGL) {
            glTracker.markLost();
            glTracker.assertAlive();
          }
          errs.push(e);
        }
        return errs;
      };
      glTracker.setStage('draw');
      drainErr();

      // Compare the same vertex, clip specialization and inputs with only the fragment mode changed.
      const compareCompact = (name, label, scale, draw, hole = false) => {
        if (compactOnly) {
          const data = Array.from(draw(name + ' compact'));
          pixels.push({ name, label, scale, data, errors: drainErr() });
          return;
        }
        const full = draw(name);
        const centerIndex = ((canvas.height / 2) * canvas.width + canvas.width / 2) * 4 + 3;
        const local = alone ? draw(name + ' compact') : null;
        const glErrors = drainErr();
        const index = drawChecks.push(null) - 1;
        pending.push(remote => {
          const compact = local || remote?.data || [];
          if (remote) {
            if (remote.name !== name || remote.label !== label || remote.scale !== scale) glErrors.push('readback order mismatch');
            glErrors.push(...remote.errors);
          }
          let maxDiff = 0, visible = 0, partial = 0;
          for (let i = 0; i < full.length; i++) {
            maxDiff = Math.max(maxDiff, Math.abs(full[i] - compact[i]));
            if (i % 4 === 3 && full[i]) {
              visible++;
              if (full[i] < 255) partial++;
            }
          }
          const center = full[centerIndex];
          const ok = !glErrors.length && full.length === compact.length && maxDiff === 0 && visible > 0 && visible < full.length / 4 &&
            partial > 0 && (hole ? center === 0 : center > 0);
          if (ok) drawPassed++;
          drawChecks[index] = { name: 'draw:compact ' + name + ' ' + label + ' @' + scale + 'x',
            ok, maxDiff, visible, partial, center, glErrors };
        });
      };

      // 1. FS_FLAT solid rect (1.0, 0.25, 0.5, 1.0) -> [255, 64, 128, 255]
      if (drawsMain) {
        const p = linkProg('FS_FLAT');
        gl.useProgram(p);
        gl.uniform2f(gl.getUniformLocation(p, 'u_vp'), W, H);
        gl.uniform2f(gl.getUniformLocation(p, 'u_origin'), 0, 0);
        const inst = new Float32Array(INST);
        inst.set([0, 0, W, H], 0);
        inst.set([0, 0, 0, 0], 4);
        inst.set([1.0, 0.25, 0.5, 1.0], 8);
        inst.set([0, 0, 0, 1], 12);
        inst.set([0, 0, W, H], 16);
        upInst(withRclip(inst));
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        const center = readPx(8, 8);
        const errs = drainErr();
        const expected = [255, 64, 128, 255];
        const ok = errs.length === 0 && near(center, expected, 2);
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS_FLAT', ok, center, expected, glErrors: errs });
      }

      // 2. FS_RECT inset rect (0.2, 0.8, 0.3, 1.0) -> center matches, outside corner transparent
      if (drawsMain) {
        const p = linkProg('FS_RECT');
        gl.useProgram(p);
        gl.uniform2f(gl.getUniformLocation(p, 'u_vp'), W, H);
        gl.uniform2f(gl.getUniformLocation(p, 'u_origin'), 0, 0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_scale'), 1.0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_top'), H);
        const inst = new Float32Array(INST);
        inst.set([2, 2, 12, 12], 0);
        inst.set([0, 0, 0, 0], 4);
        inst.set([0.2, 0.8, 0.3, 1.0], 8);
        inst.set([0, 0, 0, 1], 12);
        inst.set([0, 0, W, H], 16);
        upInst(withRclip(inst));
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        const center = readPx(8, 8);
        const corner = readPx(0, 0);
        const errs = drainErr();
        const expected = [51, 204, 77, 255];
        const ok = errs.length === 0 && near(center, expected, 2) && near(corner, [0, 0, 0, 0], 0);
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS_RECT', ok, center, corner, expected, glErrors: errs });
      }

      // 2b. FS(ONE_KIND=9) rounded hole bit-exact parity with FS(ONE_KIND=-1)
      if (drawsMain) {
        const renderHole = (progName) => {
          const p = linkProg(progName);
          gl.useProgram(p);
          const loc = (n) => gl.getUniformLocation(p, n);
          gl.uniform2f(loc('u_vp'), W, H);
          gl.uniform2f(loc('u_origin'), 0, 0);
          gl.uniform1f(loc('u_scale'), 1.0);
          gl.uniform1f(loc('u_top'), H);
          if (loc('u_ad_n')) gl.uniform1i(loc('u_ad_n'), 0);
          if (loc('u_img')) gl.uniform1i(loc('u_img'), 1);
          if (loc('u_bd')) gl.uniform1i(loc('u_bd'), 2);
          if (loc('u_ad')) gl.uniform1i(loc('u_ad'), 4);
          if (loc('u_veil')) gl.uniform1i(loc('u_veil'), 5);
          if (loc('u_atlas')) gl.uniform1i(loc('u_atlas'), 6);
          if (loc('u_ad_cur')) gl.uniform1i(loc('u_ad_cur'), 7);
          const inst = new Float32Array(INST);
          inst.set([2, 2, 12, 12], 0);
          inst.set([4, 9, 0, 0], 4);
          inst.set([1, 1, 1, 1], 8);
          inst.set([0, 0, 0, 1], 12);
          inst.set([0, 0, W, H], 16);
          inst.set([4, 4, 4, 4], 36);
          upInst(withRclip(inst));
          gl.clearColor(200 / 255, 100 / 255, 50 / 255, 1.0);
          gl.clear(gl.COLOR_BUFFER_BIT);
          // (as host.js draws a hole: destination-out)
          gl.blendFunc(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);
          gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
          gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          const buf = new Uint8Array(W * H * 4);
          gl.readPixels(0, 0, W, H, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          return buf;
        };
        const px9 = renderHole('FS(ONE_KIND=9)');
        const pxAny = renderHole('FS(ONE_KIND=-1)');
        let maxDiff = 0;
        for (let i = 0; i < px9.length; i++) maxDiff = Math.max(maxDiff, Math.abs(px9[i] - pxAny[i]));
        const centerIdx = ((H - 1 - 8) * W + 8) * 4;
        const cornerIdx = ((H - 1 - 2) * W + 2) * 4;
        const center = [px9[centerIdx], px9[centerIdx + 1], px9[centerIdx + 2], px9[centerIdx + 3]];
        const corner = [px9[cornerIdx], px9[cornerIdx + 1], px9[cornerIdx + 2], px9[cornerIdx + 3]];
        const errs = drainErr();
        const ok = errs.length === 0 && maxDiff === 0 && near(center, [0, 0, 0, 0], 0) && near(corner, [200, 100, 50, 255], 2);
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS(ONE_KIND=9)==FS(-1)', ok, center, corner, maxDiff, glErrors: errs });
      }

      // 2b'. FS(ONE_KIND=9) hole corner antialiased on a white ground at 3x, a fractional place: alpha strictly between
      // 0 and 255 where the curve crosses a pixel (not a 1-bit step), each pixel erased by as much as a black kind 0 box
      // of the same rect and corners covers it (mb_sd_box: smooth, or circular where the radius is negative).
      if (drawsMain) {
        const S = 3;
        const render = (progName, kind, rad) => {
          const p = linkProg(progName);
          gl.useProgram(p);
          const loc = (n) => gl.getUniformLocation(p, n);
          gl.uniform2f(loc('u_vp'), W / S, H / S);
          gl.uniform2f(loc('u_origin'), 0, 0);
          gl.uniform1f(loc('u_scale'), S);
          gl.uniform1f(loc('u_top'), H);
          if (loc('u_ad_n')) gl.uniform1i(loc('u_ad_n'), 0);
          if (loc('u_img')) gl.uniform1i(loc('u_img'), 1);
          if (loc('u_bd')) gl.uniform1i(loc('u_bd'), 2);
          if (loc('u_ad')) gl.uniform1i(loc('u_ad'), 4);
          if (loc('u_veil')) gl.uniform1i(loc('u_veil'), 5);
          if (loc('u_atlas')) gl.uniform1i(loc('u_atlas'), 6);
          if (loc('u_ad_cur')) gl.uniform1i(loc('u_ad_cur'), 7);
          const inst = new Float32Array(INST);
          inst.set([0.3, 0.6, 20, 20], 0);
          inst.set([rad, kind, 0, 0], 4);
          inst.set([0, 0, 0, 1], 8);
          inst.set([0, 0, 0, 1], 12);
          inst.set([-1e9, -1e9, 1e9, 1e9], 16);
          inst.set([rad, rad, rad, rad], 36);
          upInst(withRclip(inst));
          gl.clearColor(1, 1, 1, 1);
          gl.clear(gl.COLOR_BUFFER_BIT);
          if (kind === 9) gl.blendFunc(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);
          gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
          gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          const buf = new Uint8Array(W * H * 4);
          gl.readPixels(0, 0, W, H, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          return buf;
        };
        for (const rad of [4, -4]) {
          const hole = render('FS(ONE_KIND=9)', 9, rad);
          const box = render('FS(ONE_KIND=0)', 0, rad);
          let worst = 0, partial = 0;
          for (let row = 0; row < H; row++) {
            const yTop = H - 1 - row;
            for (let x = 0; x < W; x++) {
              const i = (row * W + x) * 4;
              // (the box: black over white, its cover 255 less the white left; the hole: the alpha left, premultiplied)
              worst = Math.max(worst, Math.abs(hole[i + 3] - box[i]), Math.abs(hole[i] - hole[i + 3]));
              // (the corner, its straight edges' own pixel column 0 and row 1 (at 0.9 and 1.8) left out)
              if (x >= 1 && yTop >= 2 && hole[i + 3] > 0 && hole[i + 3] < 255) partial++;
            }
          }
          const midI = ((H - 1 - 14) * W + 14) * 4;
          const mid = [hole[midI], hole[midI + 1], hole[midI + 2], hole[midI + 3]];
          const errs = drainErr();
          const ok = errs.length === 0 && worst <= 2 && partial >= 8 && near(mid, [0, 0, 0, 0], 0);
          if (ok) drawPassed++;
          drawChecks.push({ name: 'draw:FS(ONE_KIND=9) hole corner antialiased as a box (' + (rad < 0 ? 'circular' : 'smooth') + ') @3x',
            ok, partial, worst, mid, glErrors: errs });
        }
      }

      // 2c. FS(ONE_KIND=16) linear gradient bit-exact parity with FS(ONE_KIND=-1)
      if (drawsMain) {
        const renderGrad = (progName) => {
          const p = linkProg(progName);
          gl.useProgram(p);
          const loc = (n) => gl.getUniformLocation(p, n);
          gl.uniform2f(loc('u_vp'), W, H);
          gl.uniform2f(loc('u_origin'), 0, 0);
          gl.uniform1f(loc('u_scale'), 1.0);
          gl.uniform1f(loc('u_top'), H);
          if (loc('u_ad_n')) gl.uniform1i(loc('u_ad_n'), 0);
          if (loc('u_img')) gl.uniform1i(loc('u_img'), 1);
          if (loc('u_bd')) gl.uniform1i(loc('u_bd'), 2);
          if (loc('u_ad')) gl.uniform1i(loc('u_ad'), 4);
          if (loc('u_veil')) gl.uniform1i(loc('u_veil'), 5);
          if (loc('u_atlas')) gl.uniform1i(loc('u_atlas'), 6);
          if (loc('u_ad_cur')) gl.uniform1i(loc('u_ad_cur'), 7);
          const inst = new Float32Array(INST);
          inst.set([2, 2, 12, 12], 0);
          inst.set([4, 16, 0, 0], 4);
          inst.set([0.9, 0.2, 0.1, 1.0], 8);
          inst.set([0.1, 0.3, 0.9, 0.8], 12);
          inst.set([0, 0, W, H], 16);
          inst.set([0, 1.0, 0.5, 0], 20);
          inst.set([4, 4, 4, 4], 36);
          upInst(withRclip(inst));
          gl.clearColor(0, 0, 0, 0);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
          const buf = new Uint8Array(W * H * 4);
          gl.readPixels(0, 0, W, H, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          return buf;
        };
        const px16 = renderGrad('FS(ONE_KIND=16)');
        const pxAny = renderGrad('FS(ONE_KIND=-1)');
        let maxDiff = 0;
        for (let i = 0; i < px16.length; i++) maxDiff = Math.max(maxDiff, Math.abs(px16[i] - pxAny[i]));
        const pxAt = (buf, x, yTop) => {
          const idx = ((H - 1 - yTop) * W + x) * 4;
          return [buf[idx], buf[idx + 1], buf[idx + 2], buf[idx + 3]];
        };
        const startPx = pxAt(px16, 4, 5);
        const endPx = pxAt(px16, 11, 10);
        const corner = pxAt(px16, 0, 0);
        const errs = drainErr();
        const varied = startPx[3] > 200 && endPx[3] > 180 && startPx[0] > startPx[2] + 60 && endPx[2] > endPx[0] + 40;
        const ok = errs.length === 0 && maxDiff === 0 && varied && near(corner, [0, 0, 0, 0], 0);
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS(ONE_KIND=16)==FS(-1)', ok, startPx, endPx, corner, maxDiff, glErrors: errs });
      }

      // 2d. FS(ONE_KIND=16) drawing plain kind-0 (rounded solid, border, hollow) bit-exact parity with FS(ONE_KIND=0)
      if (drawsMain) {
        const renderBox = (progName, inst) => {
          const p = linkProg(progName);
          gl.useProgram(p);
          const loc = (n) => gl.getUniformLocation(p, n);
          gl.uniform2f(loc('u_vp'), W, H);
          gl.uniform2f(loc('u_origin'), 0, 0);
          gl.uniform1f(loc('u_scale'), 1.0);
          gl.uniform1f(loc('u_top'), H);
          if (loc('u_ad_n')) gl.uniform1i(loc('u_ad_n'), 0);
          if (loc('u_img')) gl.uniform1i(loc('u_img'), 1);
          if (loc('u_bd')) gl.uniform1i(loc('u_bd'), 2);
          if (loc('u_ad')) gl.uniform1i(loc('u_ad'), 4);
          if (loc('u_veil')) gl.uniform1i(loc('u_veil'), 5);
          if (loc('u_atlas')) gl.uniform1i(loc('u_atlas'), 6);
          if (loc('u_ad_cur')) gl.uniform1i(loc('u_ad_cur'), 7);
          upInst(withRclip(inst));
          gl.clearColor(0, 0, 0, 0);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
          const buf = new Uint8Array(W * H * 4);
          gl.readPixels(0, 0, W, H, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          return buf;
        };
        const mkBox = (fn) => {
          const inst = new Float32Array(INST);
          inst.set([2, 2, 12, 12], 0);
          inst.set([4, 0, 0, 0], 4);
          inst.set([0.2, 0.5, 0.9, 1.0], 8);
          inst.set([0, 0, 0, 1], 12);
          inst.set([0, 0, W, H], 16);
          inst.set([4, 4, 4, 4], 36);
          fn(inst);
          return inst;
        };
        const boxCases = [
          // solid rounded rect
          mkBox(() => {}),
          // A smooth top fade on a plain box also runs through the shared gradient program.
          mkBox((i) => { i[53] = -34; }),
          // rounded rect with 2px border
          mkBox((i) => { i[6] = 2.0; i.set([0.15, 0.7, 0.4, 1.0], 8); i.set([0.95, 0.3, 0.2, 1.0], 12); }),
          // hollow / border_over inverse compensation (v_c2.a < 0)
          mkBox((i) => { i[6] = 2.0; i.set([0.8, 0.4, 0.2, 0.9], 8); i.set([0, 0, 0, -0.6], 12); }),
        ];
        let maxDiff = 0;
        const centers = [];
        for (const inst of boxCases) {
          const a16 = renderBox('FS(ONE_KIND=16)', inst);
          const a0 = renderBox('FS(ONE_KIND=0)', inst);
          const all = renderBox('FS(ONE_KIND=-1)', inst);
          for (let k = 0; k < a16.length; k++) {
            maxDiff = Math.max(maxDiff, Math.abs(a16[k] - a0[k]), Math.abs(all[k] - a0[k]));
          }
          const ci = ((H - 1 - 8) * W + 8) * 4;
          centers.push([a16[ci], a16[ci + 1], a16[ci + 2], a16[ci + 3]]);
        }
        const errs = drainErr();
        const nonTrivial = centers[0][2] > 200 && Math.abs(centers[1][3] - 67) <= 1 && centers[2][1] > 150 && centers[3][0] > 150;
        const ok = errs.length === 0 && maxDiff === 0 && nonTrivial;
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS(ONE_KIND=16,kind0)==FS(0)', ok, centers, maxDiff, glErrors: errs });
      }

      // 2e. FS(ONE_KIND=1,ATLAS=8) drawing non-adaptive kind-11 icon (v_p.w > 0.5, non-empty 8x8 atlas) bit-exact parity with FS(ONE_KIND=11,ATLAS=8)
      {
        const iconAtlas = gl.createTexture();
        gl.activeTexture(gl.TEXTURE6);
        gl.bindTexture(gl.TEXTURE_2D_ARRAY, iconAtlas);
        gl.texStorage3D(gl.TEXTURE_2D_ARRAY, 1, gl.RGBA8, 8, 8, 1);
        gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        const atlasPx = new Uint8Array(8 * 8 * 4);
        for (let y = 0; y < 8; y++) {
          for (let x = 0; x < 8; x++) {
            const idx = (y * 8 + x) * 4;
            const inner = x >= 1 && x <= 6 && y >= 1 && y <= 6;
            atlasPx.set([255, 255, 255, inner ? 220 : 80], idx);
          }
        }
        gl.texSubImage3D(gl.TEXTURE_2D_ARRAY, 0, 0, 0, 0, 8, 8, 1, gl.RGBA, gl.UNSIGNED_BYTE, atlasPx);

        gl.activeTexture(gl.TEXTURE4);
        const adState = makeTex1x1([224, 64, 192, 96]);
        gl.activeTexture(gl.TEXTURE2);
        gl.bindTexture(gl.TEXTURE_2D, bdBlueTex);
        const render = (progName, inst, scale = 1, adaptive = false) => {
          const p = linkProg(progName);
          gl.useProgram(p);
          const loc = (n) => gl.getUniformLocation(p, n);
          gl.uniform2f(loc('u_vp'), W, H);
          gl.uniform2f(loc('u_origin'), 0, 0);
          gl.uniform1f(loc('u_scale'), scale);
          gl.uniform1f(loc('u_top'), H * scale);
          if (loc('u_img')) gl.uniform1i(loc('u_img'), 1);
          if (loc('u_bd')) gl.uniform1i(loc('u_bd'), 2);
          if (loc('u_ad')) gl.uniform1i(loc('u_ad'), 4);
          if (loc('u_veil')) gl.uniform1i(loc('u_veil'), 5);
          if (loc('u_atlas')) gl.uniform1i(loc('u_atlas'), 6);
          if (loc('u_ad_n')) gl.uniform1i(loc('u_ad_n'), adaptive ? 1 : 0);
          if (adaptive) {
            gl.uniform4f(loc('u_ad_box[0]'), 8, 8, 6, 6);
            gl.uniform1i(loc('u_ad_cur'), 1);
            gl.uniform4f(loc('u_map'), 1 / W, -1 / H, 0, 1);
            gl.uniform4f(loc('u_uvc'), 0, 0, 1, 1);
            gl.uniform2f(loc('u_glight'), 0.7071, 0.7071);
            gl.uniform4f(loc('u_gb'), 0, 0, W, H);
            gl.uniform1i(loc('u_n'), 1);
            gl.uniform4f(loc('u_shape[0]'), 2, 2, 12, 12);
            gl.uniform4f(loc('u_rad[0]'), 4, 4, 4, 4);
          }
          upInst(withRclip(inst));
          gl.clearColor(0, 0, 0, 0);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
          const buf = new Uint8Array(W * H * scale * scale * 4);
          gl.readPixels(0, 0, W * scale, H * scale, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          return buf;
        };
        const inst = new Float32Array(INST);
        inst.set([2, 2, 12, 12], 0);
        inst.set([0, 11, 2.0, 3.5], 4); // kind=11, v_p.w=3.5 (> 0.5) must NOT trigger kind-1 text gradient
        inst.set([0.9, 0.2, 0.1, 1.0], 8);
        inst.set([0, 0, 8, 8], 12);
        inst.set([0, 0, W, H], 16);
        inst.set([0, 0, 0, 0], 20);
        inst.set([0.1, 0.9, 0.2, 1.0], 36); // bright green in v_rr: would visibly leak if text gradient misfired
        if (drawsMain) {
          const px1 = render('FS(ONE_KIND=1,ATLAS=8)', inst);
          const px11 = render('FS(ONE_KIND=11,ATLAS=8)', inst);
          let maxDiff = 0;
          for (let i = 0; i < px1.length; i++) maxDiff = Math.max(maxDiff, Math.abs(px1[i] - px11[i]));
          const pxAt = (buf, x, yTop) => {
            const idx = ((H - 1 - yTop) * W + x) * 4;
            return [buf[idx], buf[idx + 1], buf[idx + 2], buf[idx + 3]];
          };
          const center = pxAt(px1, 8, 8);
          const edge = pxAt(px1, 2, 2);
          const errs = drainErr();
          const ok = errs.length === 0 && maxDiff === 0 && near(center, [198, 44, 22, 220], 3) && near(edge, [72, 16, 8, 80], 3);
          if (ok) drawPassed++;
          drawChecks.push({ name: 'draw:FS(ONE_KIND=1,kind11)==FS(11)', ok, center, edge, maxDiff, glErrors: errs });
        }
        // Compare every byte with the original programs, including rotated local and screen-space
        // clip bounds, a smooth box fade, a linear gradient, a gradient glyph and a solid icon.
        for (const scale of [2, 3]) {
          canvas.width = W * scale;
          canvas.height = H * scale;
          gl.viewport(0, 0, canvas.width, canvas.height);
          // A six-pixel ramp sampled 1.5 pixels in gives 1 / 4 linear or 67 / 256 eased (1 - u^3 (4 - 3u), u = 3 / 4).
          // Check each edge in isolation and the product where adjacent edges meet.
          const w = W * scale, h = H * scale;
          if (drawsMain) for (let mask = 0; mask < 16; mask++) {
            const flags = [1, 2, 4, 8].map(bit => !!(mask & bit));
            const [left, top, right, bottom] = flags.map(eased => (eased ? -6 : 6) / scale);
            const gradient = new Float32Array(INST);
            gradient.set([0, 0, W, H, 0, 16, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, W, H]);
            gradient[21] = 1;
            gradient.set([0, top, H, bottom, 0, left, W, right], 52);
            const fixed = render('FS(ONE_KIND=16)', gradient, scale);
            const dynamic = render('FS(ONE_KIND=-1)', gradient, scale);
            const alpha = (x, y) => fixed[((h - 1 - y) * w + x) * 4 + 3];
            const samples = [alpha(1, h / 2), alpha(w / 2, 1), alpha(w - 2, h / 2), alpha(w / 2, h - 2),
              alpha(1, 1), alpha(w - 2, 1), alpha(w - 2, h - 2), alpha(1, h - 2)];
            const edges = flags.map(eased => eased ? 67 / 256 : 1 / 4);
            const expected = edges.concat(edges.map((a, i) => a * edges[(i + 1) % 4])).map(a => Math.round(a * 255));

            // The same flags must survive the adaptive vertex rewrite. Negative
            // zero on an unused edge must leave its bit clear.
            const liquid = gradient.slice();
            liquid[5] = 6;
            liquid[14] = -1;
            liquid.set([0, top < 0 ? top : -0, H, bottom < 0 ? bottom : -0,
                        0, left < 0 ? left : -0, W, right < 0 ? right : -0], 52);
            const center = ((h / 2) * w + w / 2) * 4;
            const decoded = adaptive => Array.from(render('liquid fade flags', liquid, scale, adaptive).slice(center, center + 4));
            const slotted = decoded(true), unslotted = decoded(false);
            const identical = fixed.every((v, i) => v === dynamic[i]);
            const glErrors = drainErr();
            const ok = !glErrors.length && identical && samples.every((v, i) => v === expected[i]) &&
              near(slotted, [255, 0, mask * 17, 255], 0) && near(unslotted, [0, 255, mask * 17, 255], 0);
            if (ok) drawPassed++;
            drawChecks.push({ name: 'draw:fade flags ' + mask + ' @' + scale + 'x',
              ok, samples, expected, identical, slotted, unslotted, glErrors });
          }
          if (drawsMain) for (const kind of [0, 1, 11, 16]) {
            const sample = inst.slice();
            sample[5] = kind;
            sample.set([5, 3, 13, 14], 16);
            sample.set([0.23, 8, 8, kind === 1 ? 0 : 1], 32);
            sample.set([2, -10, 14, 4], 52);
            if (kind === 0) {
              sample.set([4, 0, 1, 0], 4);
              sample.set([0.1, 0.8, 0.4, 1], 12);
              sample.set([4, 2, 4, 2], 36);
            } else if (kind === 16) {
              sample.set([4, 16, 0, 0], 4);
              sample.set([0.1, 0.3, 0.9, 1], 12);
              sample.set([0, 1, 0.5, 0], 20);
              sample.set([4, 4, 4, 4], 36);
              sample.fill(0, 52, 56);
            } else if (kind === 1) sample[4] = 1;
            const box = kind === 0 || kind === 16;
            const full = render(box ? 'FS(ONE_KIND=16)' : 'FS(ONE_KIND=1,ATLAS=8)', sample, scale);
            const plain = render(box ? 'FS(ONE_KIND=16,PLAIN)' : 'FS(ONE_KIND=1,PLAIN,ATLAS=8)', sample, scale);
            let maxDiff = 0;
            for (let i = 0; i < full.length; i++) maxDiff = Math.max(maxDiff, Math.abs(full[i] - plain[i]));
            const channel = (x, c) => plain[((H * scale - 1 - 8 * scale) * W * scale + x * scale) * 4 + c];
            const gradient = kind !== 16 || (channel(6, 0) > channel(10, 0) && channel(6, 2) < channel(10, 2));
            const glErrors = drainErr();
            const ok = !glErrors.length && maxDiff === 0 && channel(3, 3) === 0 && channel(8, 3) > 0 && gradient;
            if (ok) drawPassed++;
            drawChecks.push({ name: 'draw:plain clip kind ' + kind + ' @' + scale + 'x', ok, maxDiff, glErrors });
          }
          // Only send quads admitted by the host to the plain program. Keep the full
          // shader as the byte-for-byte reference, including straight sides with AA.
          if (drawsMain) for (const kind of [0, 1, 11, 16]) {
            const box = kind === 0 || kind === 16;
            const sample = new Float32Array(INST);
            sample.set([5, 5, 6, 6, 0, kind, 0, 0, 0.9, 0.2, 0.1, 0.8]);
            sample.set(box ? [0.1, 0.3, 0.9, 0.8] : [0, 0, 8, 8], 12);
            sample.set([0, 0, W, H], 16);
            if (kind === 16) sample[22] = 1;
            sample.fill(2, 24, 28);
            sample.fill(1, 28, 32);
            const compare = (label, edge = false) => {
              const name = 'draw:plain clip ' + label + ' kind ' + kind + ' @' + scale + 'x';
              if (!canUsePlain(sample, scale)) {
                drawChecks.push({ name, ok: false, error: 'host requires full program' });
                return;
              }
              const full = render(box ? 'FS(ONE_KIND=16)' : 'FS(ONE_KIND=1,ATLAS=8)', sample, scale);
              const plain = render(box ? 'FS(ONE_KIND=16,PLAIN)' : 'FS(ONE_KIND=1,PLAIN,ATLAS=8)', sample, scale);
              let maxDiff = 0;
              for (let i = 0; i < full.length; i++) maxDiff = Math.max(maxDiff, Math.abs(full[i] - plain[i]));
              const alpha = (y) => full[((H * scale - 1 - y) * W * scale + 8 * scale) * 4 + 3];
              const center = alpha(8 * scale), row = 11 * scale;
              const straightAA = !edge || (alpha(row - 1) > alpha(row) && alpha(row) > 0 && alpha(row + 1) === 0);
              const glErrors = drainErr();
              const ok = !glErrors.length && maxDiff === 0 && center > 0 && center < 255 && straightAA;
              if (ok) drawPassed++;
              drawChecks.push({ name, ok, maxDiff, center, straightAA, glErrors });
            };
            compare('interior');
            // Just inside the conservative circle on its diagonal (r = 8, R = 10).
            const grow = (box ? 1 : 0) + 0.5 / scale + 0.125;
            const inset = grow + 10 - (10 - (1 + 2 / scale)) / Math.SQRT2 + 1 / 64;
            sample.set([inset, inset, W - 2 * inset, H - 2 * inset]);
            sample.fill(8, 24, 28);
            compare('near corner');
            sample.set([6, 2, 4, 12]);
            sample[19] = 11 + 0.5 / scale;
            sample.fill(3, 24, 28);
            compare('straight edge', true);
          }
          if (drawsPlain) {
            const box = new Float32Array(INST);
            box.set([0, 0, W, H, 0, 0, 0, 0, 0.2, 0.5, 0.9, 1]);
            box.set([1.25, 1.5, 14.75, 14.5], 16);
            box.set([2, 3, 4, 5], 24);
            box.set([-1, 0, 0.5, 1], 28);
            const drawBox = name => render(name, box, scale, true);
            compareCompact('FS(ONE_KIND=0)', 'unequal smooth corners', scale, drawBox);
            box.set([2.5, 0.75, 13.5, 15.25], 40);
            box.set([4, 5, 2, 3], 44);
            box.set([1, 0.5, 0, -1], 48);
            compareCompact('FS(ONE_KIND=0)', 'intersection', scale, drawBox);
            box[45] = -2;
            compareCompact('FS(ONE_KIND=-1)', 'positive outer radius wins', scale, drawBox);
            box.set([4.25, 4.5, 11.75, 11.5], 40);
            box.set([-1, -2, -3, -1.5], 44);
            compareCompact('FS(ONE_KIND=0)', 'rounded exclusion', scale, drawBox, true);
            box.fill(0, 24, 28);
            compareCompact('FS(ONE_KIND=-1)', 'hard edge and exclusion', scale, drawBox, true);
          }

          // Compare the host's fixed vertex and short fragment together against the
          // dynamic adaptive vertex and the original two-clip fragment, byte for byte.
          const compareClip = (kind, sample, label) => {
            const name = 'FS(ONE_KIND=' + kind + (kind === 7 || kind === 11 ? ',ATLAS=8)' : ')');
            if (!compactOnly) {
              const full = render(name + ' dynamic VS', sample, scale, true);
              const short = render(name + ' short clip', sample, scale, true);
              let maxDiff = 0, partial = 0;
              for (let i = 0; i < full.length; i++) {
                maxDiff = Math.max(maxDiff, Math.abs(full[i] - short[i]));
                if (i % 4 === 3 && full[i] > 0 && full[i] < 255) partial++;
              }
              const alpha = (x, y) => full[((H * scale - 1 - y * scale) * W * scale + x * scale) * 4 + 3];
              const center = alpha(8, 8), outside = alpha(3, 8);
              const glErrors = drainErr();
              const ok = !glErrors.length && maxDiff === 0 && center > 0 && outside === 0 && partial > 0;
              if (ok) drawPassed++;
              drawChecks.push({ name: 'draw:short clip ' + kind + ' ' + label + ' @' + scale + 'x',
                ok, maxDiff, center, outside, partial, glErrors });
            }
            compareCompact(name + ' short clip', label, scale, prog => render(prog, sample, scale, true));
          };
          if (drawsPlain) {
            const shadow = new Float32Array(INST);
            shadow.set([2, 2, 12, 12, 0, 2, 0, 1.5, 0.1, 0.2, 0.3, 0.8]);
            shadow.set([4.25, 2, 14, 14], 16);
            compareClip(2, shadow, 'hard edge');
          }
          // Keep the fragment fixed and compare with the original dynamic VS_AD. For
          // real quads, compare the host's dynamic fallback with the dedicated test program.
          for (const kind of [0, 7, 10, 11, 6, 13, 20, 18]) {
            const liquid = kind === 6 || kind === 13 || kind === 20;
            if (liquid ? !drawsGlass : !drawsPlain) continue;
            const sample = new Float32Array(INST);
            sample.set([2, 2, 12, 12, 0, liquid ? 6 : kind, 0, 0, 0.1, 0.1, 0.1, 0.8]);
            sample.set([0, 0, W, H], 16);
            sample.set([0, 8, 8, 12], 20);
            if (liquid) {
              sample.set([4, 6, 1.3, 2, 1, 1, 1, 0.4, 0.55, 4, -1, 1], 4);
              sample.set([-1, 4, 0.15, kind === 6 ? 2 : kind === 13 ? -1 : 0], 20);
              sample.fill(4, 36, 40);
            } else if (kind === 0) {
              sample[23] = -12;
              sample.fill(3, 36, 40);
            } else if (kind === 10) {
              sample[4] = 1.25;
              sample.set([0, 0.5, 1, 0.5], 12);
            } else if (kind === 18) {
              sample[4] = 15;
              sample.set([0, 0, 1, 0], 12);
              sample.set([1, 1, 0, 1], 36);
            } else {
              sample.set([0, 0, 8, 8], 12);
            }
            const name = 'FS(ONE_KIND=' + kind + (kind === 7 || kind === 11 ? ',ATLAS=8)' : ')');
            if (!compactOnly) {
              glTracker.setStage('draw:adaptive vertex ' + kind + ' @' + scale + 'x');
              const fixed = render(name, sample, scale, true);
              const dynamic = render(kind === 18 ? 'FS(ONE_KIND=-1)' : name + ' dynamic VS', sample, scale, true);
              let maxDiff = 0;
              for (let i = 0; i < fixed.length; i++) maxDiff = Math.max(maxDiff, Math.abs(fixed[i] - dynamic[i]));
              const center = ((H * scale - 1 - 8 * scale) * W * scale + 8 * scale) * 4;
              const rgba = Array.from(dynamic.slice(center, center + 4));
              // The light slot lifts dark ink. A pass through the base VS would leave it dark.
              const glErrors = drainErr();
              const ok = !glErrors.length && maxDiff === 0 && rgba[3] > 0 && (liquid || rgba[0] > rgba[3] / 2);
              if (ok) drawPassed++;
              drawChecks.push({ name: 'draw:adaptive vertex ' + kind + ' @' + scale + 'x', ok, maxDiff, rgba, glErrors });
              // A flat varying is a triangle's last vertex's in WebGL2, its first one's on ANGLE over a Vulkan without
              // VK_EXT_provoking_vertex: the same triangles, each turned to end at its first vertex, draw the same pixels.
              glTracker.setStage('draw:first vertex flat ' + kind + ' @' + scale + 'x');
              gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
              gl.bufferSubData(gl.ARRAY_BUFFER, 0, new Float32Array([1, 0, 1, 0, 1, 2, 0, 0, 0, 1, 0, 4, 1, 1, 5, 0, 1, 3]));
              const first = render(kind === 18 ? 'FS(ONE_KIND=-1)' : name + ' dynamic VS', sample, scale, true);
              gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
              gl.bufferSubData(gl.ARRAY_BUFFER, 0, QUAD);
              let firstDiff = 0;
              for (let i = 0; i < first.length; i++) firstDiff = Math.max(firstDiff, Math.abs(first[i] - dynamic[i]));
              const firstErrors = drainErr();
              const firstOk = !firstErrors.length && firstDiff === 0;
              if (firstOk) drawPassed++;
              drawChecks.push({ name: 'draw:first vertex flat ' + kind + ' @' + scale + 'x', ok: firstOk, maxDiff: firstDiff,
                rgba: Array.from(first.slice(center, center + 4)), last: rgba, glErrors: firstErrors });
            }
            if (kind === 18 || kind === 6) {
              sample.set([2.25, 2.5, 13.75, 13.5], 16);
              sample.set([3, 4, 5, 2], 24);
              sample.set([1, -1, 0, 0.5], 28);
              compareCompact(kind === 18 ? 'FS(ONE_KIND=-1)' : name, kind === 18 ? 'quad' : 'merged',
                scale, prog => render(prog, sample, scale, true));
            }
            if (kind === 0 || kind === 7 || kind === 11 || kind === 20) {
              sample.set([4 + 0.5 / scale, 2, 14 + 0.5 / scale, 14], 16);
              compareClip(kind, sample, 'hard edge');
              if (kind !== 20) {
                sample.set([2, 3, 4, 5], 24);
                compareClip(kind, sample, 'unequal radii');
                sample.fill(5, 24, 28);
                compareClip(kind, sample, 'capsule');
              }
            }
          }
        }
        canvas.width = W;
        canvas.height = H;
        gl.viewport(0, 0, W, H);
        gl.activeTexture(gl.TEXTURE6);
        gl.bindTexture(gl.TEXTURE_2D_ARRAY, null);
        gl.deleteTexture(iconAtlas);
        gl.deleteTexture(adState);
        gl.activeTexture(gl.TEXTURE0);
      }

      // 3. FS(ONE_KIND=0) rounded solid rect (0.2, 0.5, 0.9, 1.0, radius=6) -> center matches, rounded corner transparent
      if (drawsMain) {
        const p = linkProg('FS(ONE_KIND=0)');
        gl.useProgram(p);
        gl.uniform2f(gl.getUniformLocation(p, 'u_vp'), W, H);
        gl.uniform2f(gl.getUniformLocation(p, 'u_origin'), 0, 0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_scale'), 1.0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_top'), H);
        const inst = new Float32Array(INST);
        inst.set([0, 0, W, H], 0);
        inst.set([6.0, 0.0, 0.0, 0.0], 4);
        inst.set([0.2, 0.5, 0.9, 1.0], 8);
        inst.set([0, 0, 0, 1], 12);
        inst.set([0, 0, W, H], 16);
        inst.set([6.0, 6.0, 6.0, 6.0], 36);
        upInst(withRclip(inst));
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        const center = readPx(8, 8);
        const corner = readPx(0, 0);
        const errs = drainErr();
        const expected = [51, 128, 230, 255];
        const ok = errs.length === 0 && near(center, expected, 2) && near(corner, [0, 0, 0, 0], 0);
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS(ONE_KIND=0)', ok, center, corner, expected, glErrors: errs });

        // 3b. Circular vs smooth corner shoulder on a 200x200 r=60 box at p_box=(20.5, 13.5):
        //     smooth superellipse is opaque (d~=-0.8), circular arc (negative r=-60) is transparent (d~=+0.9).
        inst.set([-12, -5, 200, 200], 0);
        inst.set([60.0, 0.0, 0.0, 0.0], 4);
        inst.set([-12, -5, 200, 200], 16);
        inst.set([60.0, 60.0, 60.0, 60.0], 36);
        upInst(withRclip(inst));
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        const smoothShoulder = readPx(8, 8);

        inst.set([-60.0, 0.0, 0.0, 0.0], 4);
        inst.set([-60.0, -60.0, -60.0, -60.0], 36);
        upInst(withRclip(inst));
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        const circShoulder = readPx(8, 8);
        const errsCirc = drainErr();
        const okCirc = errsCirc.length === 0 && near(smoothShoulder, expected, 2) && near(circShoulder, [0, 0, 0, 0], 0);
        if (okCirc) drawPassed++;
        drawChecks.push({ name: 'draw:FS(ONE_KIND=0) circular_corners', ok: okCirc, center: smoothShoulder, corner: circShoulder, expected, glErrors: errsCirc });
      }

      // 4. FS(ONE_KIND=13) Liquid Glass over blue & red backdrop textures (proves real u_bd sampling). An unmerged
      // liquid (merge radius <= 0, u_n = 0) is drawn by the single liquid's program, as the host's draw loop does;
      // FS(ONE_KIND=6) is the merged group's only (no droplet, no single-shape branch)
      if (drawsGlass) {
        const p = linkProg('FS(ONE_KIND=13)');
        gl.useProgram(p);
        gl.uniform2f(gl.getUniformLocation(p, 'u_vp'), W, H);
        gl.uniform2f(gl.getUniformLocation(p, 'u_origin'), 0, 0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_scale'), 1.0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_top'), H);
        const uAtlas = gl.getUniformLocation(p, 'u_atlas');
        const uBd = gl.getUniformLocation(p, 'u_bd');
        const uAd = gl.getUniformLocation(p, 'u_ad');
        if (uAtlas) gl.uniform1i(uAtlas, 0);
        if (uBd) gl.uniform1i(uBd, 2);
        if (uAd) gl.uniform1i(uAd, 4);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, whiteTex);
        gl.activeTexture(gl.TEXTURE4);
        gl.bindTexture(gl.TEXTURE_2D, whiteTex);
        const uMap = gl.getUniformLocation(p, 'u_map');
        const uUvc = gl.getUniformLocation(p, 'u_uvc');
        const uGb = gl.getUniformLocation(p, 'u_gb');
        const uN = gl.getUniformLocation(p, 'u_n');
        const uGlight = gl.getUniformLocation(p, 'u_glight');
        const uAdN = gl.getUniformLocation(p, 'u_ad_n');
        if (uMap) gl.uniform4f(uMap, 1.0 / W, -1.0 / H, 0.0, 1.0);
        if (uUvc) gl.uniform4f(uUvc, 0.0, 0.0, 1.0, 1.0);
        if (uGb) gl.uniform4f(uGb, 0.0, 0.0, W, H);
        if (uN) gl.uniform1i(uN, 0);
        if (uGlight) gl.uniform2f(uGlight, 0.7071, 0.7071);
        if (uAdN) gl.uniform1i(uAdN, 0);
        const inst = new Float32Array(INST);
        inst.set([2, 2, 12, 12], 0);
        inst.set([4.0, 6.0, 1.3, 2.0], 4);
        inst.set([1.0, 1.0, 1.0, 0.30], 8);
        inst.set([0.55, 4.0, 0.0, 1.0], 12);
        inst.set([0, 0, W, H], 16);
        inst.set([-1.0, 4.0, 0.15, 0.0], 20);
        upInst(withRclip(inst));

        // Pass A: blue backdrop [64, 160, 224, 255]
        gl.activeTexture(gl.TEXTURE2);
        gl.bindTexture(gl.TEXTURE_2D, bdBlueTex);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        const blueCenter = readPx(8, 8);

        // Pass B: red backdrop [224, 64, 64, 255]
        gl.activeTexture(gl.TEXTURE2);
        gl.bindTexture(gl.TEXTURE_2D, bdRedTex);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
        const redCenter = readPx(8, 8);

        const errs = drainErr();
        const blueOk = blueCenter[3] > 0 && blueCenter[2] > blueCenter[0] + 40;
        const redOk = redCenter[3] > 0 && redCenter[0] > redCenter[2] + 40;
        const ok = errs.length === 0 && blueOk && redOk;
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS(ONE_KIND=13)', ok, center: blueCenter, redCenter, glErrors: errs });
      }

      // 4b. Bit-exact 64x64 patterned-backdrop parity:
      //     FS(ONE_KIND=20) regular single liquid == FS(ONE_KIND=13) across light/transitional/dark-adaptive/overlay/tinted+spot
      //     FS(ONE_KIND=21) clear/droplet single liquid == FS(ONE_KIND=13) across slider-droplet/tab-dispersion/clear-veil
      if (drawsGlass) {
        const PW = 64, PH = 64;
        const patData = new Uint8Array(PW * PH * 4);
        for (let y = 0; y < PH; y++) {
          for (let x = 0; x < PW; x++) {
            const idx = (y * PW + x) * 4;
            const stripe = (((x >> 2) + (y >> 2)) & 1) ? 220 : 40;
            patData[idx] = Math.round((x / (PW - 1)) * 255);
            patData[idx + 1] = Math.round((y / (PH - 1)) * 255);
            patData[idx + 2] = stripe;
            patData[idx + 3] = 255;
          }
        }
        const bdPatTex = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, bdPatTex);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, PW, PH, 0, gl.RGBA, gl.UNSIGNED_BYTE, patData);

        canvas.width = PW;
        canvas.height = PH;
        gl.viewport(0, 0, PW, PH);

        const renderLiquid = (progName, inst, scale = 1) => {
          const p = linkProg(progName);
          gl.useProgram(p);
          const loc = (n) => gl.getUniformLocation(p, n);
          gl.uniform2f(loc('u_vp'), PW, PH);
          gl.uniform2f(loc('u_origin'), 0, 0);
          gl.uniform1f(loc('u_scale'), scale);
          gl.uniform1f(loc('u_top'), PH * scale);
          if (loc('u_atlas')) gl.uniform1i(loc('u_atlas'), 0);
          if (loc('u_bd')) gl.uniform1i(loc('u_bd'), 2);
          if (loc('u_ad')) gl.uniform1i(loc('u_ad'), 4);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, whiteTex);
          gl.activeTexture(gl.TEXTURE2);
          gl.bindTexture(gl.TEXTURE_2D, bdPatTex);
          gl.activeTexture(gl.TEXTURE4);
          gl.bindTexture(gl.TEXTURE_2D, whiteTex);
          if (loc('u_map')) gl.uniform4f(loc('u_map'), 1.0 / PW, -1.0 / PH, 0.0, 1.0);
          if (loc('u_uvc')) gl.uniform4f(loc('u_uvc'), 0.0, 0.0, 1.0, 1.0);
          if (loc('u_gb')) gl.uniform4f(loc('u_gb'), 0.0, 0.0, PW, PH);
          if (loc('u_n')) gl.uniform1i(loc('u_n'), 0);
          if (loc('u_glight')) gl.uniform2f(loc('u_glight'), 0.7071, 0.7071);
          if (loc('u_ad_n')) gl.uniform1i(loc('u_ad_n'), 0);
          upInst(withRclip(inst));
          gl.clearColor(0, 0, 0, 0);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
          const buf = new Uint8Array(PW * PH * scale * scale * 4);
          gl.readPixels(0, 0, PW * scale, PH * scale, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          return buf;
        };
        const maxByteDiff = (a, b) => {
          let m = 0;
          for (let i = 0; i < a.length; i++) m = Math.max(m, Math.abs(a[i] - b[i]));
          return m;
        };
        const mkLiq = (fn) => {
          const inst = new Float32Array(INST);
          inst.set([4, 4, 56, 56], 0);
          inst.set([16.0, 6.0, 1.3, 6.0], 4);
          inst.set([1.0, 1.0, 1.0, 0.40], 8);
          inst.set([0.55, 8.0, 0.0, 1.0], 12);
          inst.set([0, 0, PW, PH], 16);
          inst.set([-1.0, 8.0, 0.15, 0.0], 20);
          inst.set([16.0, 16.0, 16.0, 16.0], 36);
          fn(inst);
          return inst;
        };

        // 5 Regular single liquid cases (light, transitional 0<regMix<1, dark adaptive, 0xCC overlay, tinted+spot)
        const regCases = [
          mkLiq((i) => { i[11] = 0.30; }),
          mkLiq((i) => { i[11] = 0.15; }),
          mkLiq((i) => { i.set([0.08, 0.08, 0.09, 0.50], 8); i[14] = -1.0; }),
          mkLiq((i) => { i.set([0.96, 0.96, 0.98, 0.80], 8); }),
          mkLiq((i) => { i.set([0.10, 0.48, 0.95, 0.55], 8); i[14] = 1.0 + 256.0 * 4096.0 + 256.0; }),
        ];
        if (drawsGlass) {
          let dReg = 0;
          for (const inst of regCases) {
            dReg = Math.max(dReg, maxByteDiff(renderLiquid('FS(ONE_KIND=20)', inst), renderLiquid('FS(ONE_KIND=13)', inst)));
          }
          const regErrs = drainErr();
          const regOk = regErrs.length === 0 && dReg === 0;
          if (regOk) drawPassed++;
          drawChecks.push({ name: 'draw:FS(ONE_KIND=20)==FS(13)', ok: regOk, maxDiff: dReg, cases: regCases.length, glErrors: regErrs });
        }

        // 3 Clear/droplet single liquid cases (slider role 1, lifted tab wide dispersion role 4, clear veil 0.102)
        const clrCases = [
          mkLiq((i) => { i[7] = -16.0; i.set([1, 1, 1, 0.0], 8); i[12] = 0.85; i[13] = 8.0; i[21] = 9.0; i[22] = 0.06; }),
          mkLiq((i) => { i[7] = -64.16; i.set([1, 1, 1, 0.0], 8); i[12] = 1.0; i[13] = 8.0; i[21] = 9.0; i[22] = 0.16; }),
          mkLiq((i) => { i[7] = 0.0; i.set([1, 1, 1, 0.102], 8); i[12] = 0.70; i[13] = 8.0; i[21] = 6.0; i[22] = 0.0; }),
        ];
        if (drawsGlass) {
          let dClr = 0;
          for (const inst of clrCases) {
            dClr = Math.max(dClr, maxByteDiff(renderLiquid('FS(ONE_KIND=21)', inst), renderLiquid('FS(ONE_KIND=13)', inst)));
          }
          const clrErrs = drainErr();
          const clrOk = clrErrs.length === 0 && dClr === 0;
          if (clrOk) drawPassed++;
          drawChecks.push({ name: 'draw:FS(ONE_KIND=21)==FS(13)', ok: clrOk, maxDiff: dClr, cases: clrCases.length, glErrors: clrErrs });
        }

        for (const scale of [2, 3]) {
          canvas.width = PW * scale;
          canvas.height = PH * scale;
          gl.viewport(0, 0, canvas.width, canvas.height);
          const check = (name, label, inst) =>
            compareCompact(name, label, scale, prog => renderLiquid(prog, inst, scale));
          check('FS(ONE_KIND=13)', 'transition', mkLiq(i => { i[11] = 0.105; }));
          for (const side of [-1, -2]) {
            check('FS(ONE_KIND=13)', 'tail ' + side, mkLiq(i => { i[23] = side; }));
          }
          check('FS(ONE_KIND=20) short clip', 'regular', regCases[0]);
          check('FS(ONE_KIND=20)', 'rounded clip', mkLiq(i => {
            i.set([6.25, 5.5, 58.75, 59.5], 16);
            i.set([20, 18, 16, 22], 24);
            i.set([0, 0.5, 1, -1], 28);
          }));
          for (const [i, inst] of clrCases.entries()) check('FS(ONE_KIND=21)', 'clear ' + i, inst);
        }

        gl.deleteTexture(bdPatTex);
        canvas.width = W;
        canvas.height = H;
        gl.viewport(0, 0, W, H);
      }

      // 5. Atlas pages: an 8-texel two-page array (page 0 red, page 1 blue); a colour glyph (kind 3) whose v is 0 is
      // drawn from page 0, one whose v is 8 (a page down) from page 1
      if (drawsMain) {
        const p = linkProg('FS(ONE_KIND=3,ATLAS=8)');
        gl.useProgram(p);
        gl.uniform2f(gl.getUniformLocation(p, 'u_vp'), W, H);
        gl.uniform2f(gl.getUniformLocation(p, 'u_origin'), 0, 0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_scale'), 1.0);
        gl.uniform1f(gl.getUniformLocation(p, 'u_top'), H);
        const uAtlas = gl.getUniformLocation(p, 'u_atlas');
        if (uAtlas) gl.uniform1i(uAtlas, 0);
        const pages = gl.createTexture();
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D_ARRAY, pages);
        gl.texStorage3D(gl.TEXTURE_2D_ARRAY, 1, gl.RGBA8, 8, 8, 2);
        gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        const fill = (r, g, b) => {
          const px = new Uint8Array(8 * 8 * 4);
          for (let i = 0; i < 64; i++) px.set([r, g, b, 255], i * 4);
          return px;
        };
        gl.texSubImage3D(gl.TEXTURE_2D_ARRAY, 0, 0, 0, 0, 8, 8, 1, gl.RGBA, gl.UNSIGNED_BYTE, fill(230, 40, 30));
        gl.texSubImage3D(gl.TEXTURE_2D_ARRAY, 0, 0, 0, 1, 8, 8, 1, gl.RGBA, gl.UNSIGNED_BYTE, fill(30, 60, 220));
        const drawPage = (v) => {
          const inst = new Float32Array(INST);
          inst.set([2, 2, 12, 12], 0);
          inst.set([0, 3, 0, 0], 4);
          inst.set([1, 1, 1, 1], 8);
          inst.set([0, v, 8, 8], 12);
          inst.set([0, 0, W, H], 16);
          upInst(withRclip(inst));
          gl.clearColor(0, 0, 0, 0);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.drawArraysInstanced(gl.TRIANGLES, 0, 6, 1);
          return readPx(8, 8);
        };
        const page0 = drawPage(0);
        const page1 = drawPage(8);
        const errs = drainErr();
        const ok = errs.length === 0 && near(page0, [230, 40, 30, 255], 3) && near(page1, [30, 60, 220, 255], 3);
        if (ok) drawPassed++;
        drawChecks.push({ name: 'draw:FS(ONE_KIND=3,ATLAS=8) atlas pages', ok, page0, page1, glErrors: errs });
        gl.bindTexture(gl.TEXTURE_2D_ARRAY, null);
        gl.deleteTexture(pages);
      }

      gl.deleteTexture(whiteTex);
      gl.deleteTexture(bdBlueTex);
      gl.deleteTexture(bdRedTex);
      gl.bindVertexArray(null);
      gl.deleteVertexArray(vao);
    }

    // Real WebGL2 production-shader readback smoke (V1..V9 2D ROI) using FS(ONE_KIND=13), the unmerged liquid's program
    const vectorResults = [];
    let vectorsPassed = 0;
    const pushVec = (name, ok, got, expected) => {
      if (ok) vectorsPassed++;
      vectorResults.push({ name, ok, got, expected });
    };
    const mkProg = (item) => {
      const cached = compiledProgs.get(item.name);
      if (!cached) throw new Error('Missing precompiled WebGL2 program: ' + item.name);
      return cached;
    };
    if (drawsGlass && passed === programs.length) {
      glTracker.setStage('vectors');
      const W = 320, H = 240, SCALE = 2.0;
      canvas.width = W;
      canvas.height = H;
      gl.viewport(0, 0, W, H);

      const prog = compiledProgs.get('FS(ONE_KIND=13)');
      gl.useProgram(prog);

      const bdTex = gl.createTexture();
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, bdTex);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);

      const u = (n) => gl.getUniformLocation(prog, n);
      gl.uniform2f(u('u_vp'), W / SCALE, H / SCALE);
      gl.uniform2f(u('u_origin'), 0.0, 0.0);
      gl.uniform4f(u('u_gb'), 0.0, 0.0, 0.0, 0.0);
      gl.uniform1f(u('u_scale'), SCALE);
      gl.uniform1f(u('u_top'), H);
      gl.uniform1i(u('u_bd'), 0);
      if (u('u_ad')) gl.uniform1i(u('u_ad'), 0);
      if (u('u_atlas')) gl.uniform1i(u('u_atlas'), 0);
      gl.uniform4f(u('u_map'), SCALE / W, SCALE / H, 0.0, 0.0);
      gl.uniform4f(u('u_uvc'), 0.0, 0.0, 1.0, 1.0);
      gl.uniform1i(u('u_n'), 0);
      gl.uniform2f(u('u_glight'), 0.70710678, 0.70710678);
      gl.uniform1i(u('u_ad_n'), 0);

      gl.enable(gl.BLEND);
      gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);

      const sampleGlass = (bg, tint, blur, rim, bezel, refract, chroma, adaptive) => {
        const bgByte = new Uint8Array([
          Math.round(bg[0] * 255),
          Math.round(bg[1] * 255),
          Math.round(bg[2] * 255),
          255,
        ]);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, bdTex);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, bgByte);

        gl.clearColor(bg[0], bg[1], bg[2], 1.0);
        gl.clear(gl.COLOR_BUFFER_BIT);

        va4(0, 20.0, 20.0, 120.0, 80.0); // a_rect
        va4(1, 20.0, 6.0, 1.0, blur); // a_p
        va4(2, tint[0], tint[1], tint[2], tint[3]); // a_color
        va4(3, rim, bezel, adaptive ? -1.0 : 0.0, 1.0); // a_c2
        va4(4, 0.0, 0.0, 1e9, 1e9); // a_clip
        va4(5, -1.0, refract, chroma, 0.0); // a_pad
        va4(6, 0.0, 0.0, 0.0, 0.0); // a_rc
        va4(7, 0.0, 0.0, 0.0, 0.0); // a_rs
        va4(8, 0.0, 0.0, 0.0, 0.0); // a_rot
        va4(9, 20.0, 20.0, 20.0, 20.0); // a_rr
        va4(10, 0.0, 0.0, 1e9, 1e9); // a_oclip
        va4(11, 0.0, 0.0, 0.0, 0.0); // a_orc
        va4(12, 0.0, 0.0, 0.0, 0.0); // a_ors
        va4(13, 0.0, 0.0, 0.0, 0.0); // a_fade
        va4(14, 0.0, 0.0, 0.0, 0.0); // a_fadex

        gl.drawArrays(gl.TRIANGLES, 0, 6);
        const px = new Uint8Array(4);
        gl.readPixels(160, 120, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
        return [px[0], px[1], px[2]];
      };

      const darkTint = [32 / 255, 32 / 255, 32 / 255, 103 / 255];
      const lightTint = [253 / 255, 252 / 255, 253 / 255, 103 / 255];
      const vectors = [
        {
          name: 'V1 dark regular on #000000',
          got: sampleGlass([0, 0, 0], darkTint, 1.2, 0.6, 14.0, 20.0, 0.06, false),
          check: ([r, g, b]) => Math.abs(r - 34) <= 3 && Math.abs(g - 34) <= 3 && Math.abs(b - 34) <= 3,
          expected: '(34,34,34) +/-3',
        },
        {
          name: 'V2 dark regular on #1B1C1F',
          got: sampleGlass([27 / 255, 28 / 255, 31 / 255], darkTint, 1.2, 0.6, 14.0, 20.0, 0.06, false),
          check: ([r, g, b]) => Math.abs(r - 58) <= 3 && Math.abs(g - 59) <= 3 && Math.abs(b - 62) <= 3,
          expected: '(58,59,62) +/-3',
        },
        {
          name: 'V3 dark adaptive regular on #FFFFFF',
          got: sampleGlass([1, 1, 1], darkTint, 1.2, 0.6, 14.0, 20.0, 0.06, true),
          check: ([r, g, b]) => Math.abs(r - 90) <= 3 && Math.abs(g - 90) <= 3 && Math.abs(b - 90) <= 3,
          expected: '(90,90,90) +/-3',
        },
        {
          name: 'V4 light regular on #0088FF',
          got: sampleGlass([0, 136 / 255, 1], lightTint, 1.2, 0.6, 14.0, 20.0, 0.06, false),
          check: ([r, g, b]) => {
            const mx = Math.max(r, g, b), mn = Math.min(r, g, b);
            const sat = mx > 0 ? (mx - mn) / mx : 0;
            return Math.abs(r - 89) <= 4 && Math.abs(g - 206) <= 4 && Math.abs(b - 255) <= 4 && sat >= 0.62;
          },
          expected: '(89,206,255) +/-4 & HSV S>=0.62',
        },
        {
          name: 'V5 pure clear on (0,255,64)',
          got: sampleGlass([0, 1, 64 / 255], [1, 1, 1, 0], 0.0, 0.0, 8.0, 0.0, 0.0, false),
          check: ([r, g, b]) => Math.abs(r - 0) <= 2 && Math.abs(g - 255) <= 2 && Math.abs(b - 64) <= 2,
          expected: '(0,255,64) +/-2',
        },
        {
          name: 'V6 high-density light 0xD9 on (0,0.4,1)',
          got: sampleGlass([0, 0.4, 1], [253 / 255, 252 / 255, 253 / 255, 217 / 255], 2.0, 0.6, 14.0, 20.0, 0.06, false),
          check: ([r]) => r >= 184,
          expected: 'R >= 184',
        },
        {
          name: 'V7 opaque light 0xFF on (0,0.4,1)',
          got: sampleGlass([0, 0.4, 1], [253 / 255, 252 / 255, 253 / 255, 1.0], 2.0, 0.6, 14.0, 20.0, 0.06, false),
          check: ([r, g, b]) => Math.abs(r - 253) <= 2 && Math.abs(g - 252) <= 2 && Math.abs(b - 253) <= 2,
          expected: '(253,252,253) +/-2',
        },
      ];

      for (const v of vectors) {
        const ok = v.check(v.got);
        if (ok) vectorsPassed++;
        vectorResults.push({
          name: v.name,
          ok,
          got: v.got,
          expected: v.expected,
        });
      }

      // Background blit program so run2D renders the actual 2D backdrop (e.g. green track) before blending glass
      const bgVs = gl.createShader(gl.VERTEX_SHADER);
      gl.shaderSource(bgVs, '#version 300 es\\nout vec2 v_uv;\\nvoid main(){\\n  vec2 p = vec2((gl_VertexID == 1 || gl_VertexID == 4 || gl_VertexID == 5) ? 1.0 : -1.0,\\n                (gl_VertexID == 2 || gl_VertexID == 3 || gl_VertexID == 5) ? -1.0 : 1.0);\\n  v_uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\\n  gl_Position = vec4(p, 0.0, 1.0);\\n}');
      gl.compileShader(bgVs);
      const bgFs = gl.createShader(gl.FRAGMENT_SHADER);
      gl.shaderSource(bgFs, '#version 300 es\\nprecision highp float;\\nuniform sampler2D u_tex;\\nin vec2 v_uv;\\nout vec4 o;\\nvoid main(){ o = texture(u_tex, v_uv); }');
      gl.compileShader(bgFs);
      const bgProg = gl.createProgram();
      gl.attachShader(bgProg, bgVs);
      gl.attachShader(bgProg, bgFs);
      gl.linkProgram(bgProg);
      const bgTexLoc = gl.getUniformLocation(bgProg, 'u_tex');

      // Real 2D multi-pixel ROI gates V8 & V9 (using full 2D backdrop textures at 3x & 2x!)
      const run2D = (wPt, hPt, sc, fillBgFn, glass) => {
        const W2 = Math.round(wPt * sc), H2 = Math.round(hPt * sc);
        if (canvas.width !== W2 || canvas.height !== H2) {
          canvas.width = W2;
          canvas.height = H2;
        }
        gl.viewport(0, 0, W2, H2);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, bdTex);
        if (fillBgFn) {
          const bgTexBuf = new Uint8Array(W2 * H2 * 4);
          for (let py = 0; py < H2; py++) {
            const ptY = (py + 0.5) / sc;
            for (let px = 0; px < W2; px++) {
              const ptX = (px + 0.5) / sc;
              const c = fillBgFn(ptX, ptY);
              const i = (py * W2 + px) * 4;
              bgTexBuf[i] = c[0]; bgTexBuf[i + 1] = c[1]; bgTexBuf[i + 2] = c[2]; bgTexBuf[i + 3] = 255;
            }
          }
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, W2, H2, 0, gl.RGBA, gl.UNSIGNED_BYTE, bgTexBuf);
        }

        // Blit 2D backdrop texture onto framebuffer before blending glass (matches Metal/GLES3/D3D11)
        gl.useProgram(bgProg);
        gl.disable(gl.BLEND);
        gl.uniform1i(bgTexLoc, 0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);

        gl.useProgram(prog);
        gl.enable(gl.BLEND);
        gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        gl.uniform2f(u('u_vp'), wPt, hPt);
        gl.uniform1f(u('u_scale'), sc);
        gl.uniform1f(u('u_top'), H2);
        gl.uniform4f(u('u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
        gl.uniform4f(u('u_uvc'), 0.5 / W2, 0.5 / H2, 1.0 - 0.5 / W2, 1.0 - 0.5 / H2);

        va4(0, glass.x, glass.y, glass.w, glass.h);
        va4(1, glass.r, 6.0, 1.0, glass.blurSlot);
        const col = glass.col || [1.0, 1.0, 1.0, 0.0];
        va4(2, col[0], col[1], col[2], col[3]);
        va4(3, glass.rim, glass.bezel, 0.0, 1.0);
        va4(4, 0.0, 0.0, 1e9, 1e9);
        va4(5, -1.0, glass.refract, glass.chroma, 0.0);
        va4(9, glass.r, glass.r, glass.r, glass.r);
        gl.drawArrays(gl.TRIANGLES, 0, 6);

        const out = new Uint8Array(W2 * H2 * 4);
        gl.readPixels(0, 0, W2, H2, gl.RGBA, gl.UNSIGNED_BYTE, out);
        // Flip Y so (x, y) is top-down matching Metal/GLES3/D3D11
        const at = (x, y) => {
          const fy = H2 - 1 - y;
          const idx = (fy * W2 + x) * 4;
          return [out[idx], out[idx + 1], out[idx + 2]];
        };
        const rgbaAt = (x, y) => {
          const fy = H2 - 1 - y;
          const idx = (fy * W2 + x) * 4;
          return [out[idx], out[idx + 1], out[idx + 2], out[idx + 3]];
        };
        const lumaAt = (x, y) => {
          const [r, g, b] = at(x, y);
          return Math.floor((r * 2126 + g * 7152 + b * 722) / 10000);
        };
        return { at, rgbaAt, lumaAt, W2, H2 };
      };

      // V8: Slider 2D ROI (Dark + Monotonicity + Light + dropRole=0 magnifier)
      {
        const s = run2D(160, 100, 3, (x, y) => {
          if (y >= 47 && y <= 53 && x >= 10 && x <= 150) {
            return x < 80 ? [0, 136, 255] : [104, 104, 110];
          }
          return [28, 28, 30];
        }, { x: 51, y: 31, w: 58, h: 38, r: 19, blurSlot: -16, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        let bestB = 0, blueDx = -1, bestG = 0, greyDx = -1;
        for (let i = 0; i <= 18; i++) {
          const dxPt = (i + 0.5) / 3;
          let cb = 0, cg = 0;
          for (let y = 93; y < 207; y++) {
            const [rb, , bb] = s.at(153 + i, y);
            if (bb - rb > 100) cb++;
            if (s.lumaAt(326 - i, y) > 60) cg++;
          }
          if (cb / 3 > bestB) { bestB = cb / 3; blueDx = dxPt; }
          if (cg / 3 > bestG) { bestG = cg / 3; greyDx = dxPt; }
        }
        let c55B = 0, c55G = 0;
        for (let y = 93; y < 207; y++) {
          const [r, , b] = s.at(169, y);
          if (b - r > 100) c55B++;
          if (s.lumaAt(310, y) > 72) c55G++;
        }
        const h55B = c55B / 3, h55G = c55G / 3;
        const [rl, , bl] = s.at(237, 150), [rr, , br] = s.at(243, 150);
        const [rt, , bt] = s.at(156, 105), [rbo, , bbo] = s.at(156, 195);
        const yHair = s.lumaAt(240, 93), yRim = s.lumaAt(240, 95), ySh = s.lumaAt(240, 99), yDome = s.lumaAt(240, 120), yLow = s.lumaAt(240, 165);

        const sm = run2D(160, 100, 3, (_x, y) => {
          const t = Math.max(0, Math.min(1, (y - 31) / 38));
          return [0, Math.round(t * 255), 0];
        }, { x: 51, y: 31, w: 58, h: 38, r: 19, blurSlot: -16, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        let monoOk = true, prevG = -1;
        for (let y = 138; y <= 162; y++) {
          const g = sm.at(159, y)[1];
          if (prevG >= 0 && g < prevG - 2) monoOk = false;
          prevG = g;
        }

        const sl = run2D(160, 100, 3, (x, y) => {
          if (y >= 47 && y <= 53 && x >= 10 && x <= 150) {
            return x < 80 ? [0, 136, 255] : [115, 115, 122];
          }
          return [255, 255, 255];
        }, { x: 51, y: 31, w: 58, h: 38, r: 19, blurSlot: -16, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        let lBestB = 0, lDxB = -1, lBestG = 0, lDxG = -1;
        for (let i = 0; i <= 18; i++) {
          const dxPt = (i + 0.5) / 3;
          let cb = 0, cg = 0;
          for (let y = 93; y < 207; y++) {
            const [rb, , bb] = sl.at(153 + i, y);
            if (bb - rb > 100) cb++;
            const lg = sl.lumaAt(326 - i, y);
            if (lg > 40 && lg < 175) cg++;
          }
          if (cb / 3 > lBestB) { lBestB = cb / 3; lDxB = dxPt; }
          if (cg / 3 > lBestG) { lBestG = cg / 3; lDxG = dxPt; }
        }
        let lc55B = 0, lc55G = 0;
        for (let y = 93; y < 207; y++) {
          const [r, , b] = sl.at(169, y);
          if (b - r > 100) lc55B++;
          const lg55 = sl.lumaAt(310, y);
          if (lg55 > 40 && lg55 < 175) lc55G++;
        }
        const lh55B = lc55B / 3, lh55G = lc55G / 3;
        const [lrl, , lbl] = sl.at(237, 150), [lrr, , lbr] = sl.at(243, 150);
        const [lrt, , lbt] = sl.at(156, 105), [lrbo, , lbbo] = sl.at(156, 195);
        const lHair = sl.lumaAt(240, 93), lRim = sl.lumaAt(240, 95), lSh = sl.lumaAt(240, 99), lDome = sl.lumaAt(240, 120), lLow = sl.lumaAt(240, 165);
        const lightOk = lBestB >= 9.5 && lBestB <= 12.5 && lDxB >= 0.33 && lDxB <= 1.50 &&
          lBestG >= 9.5 && lBestG <= 12.5 && lDxG >= 0.33 && lDxG <= 1.50 &&
          lh55B >= 5.6 && lh55B <= 6.4 && lh55G >= 5.6 && lh55G <= 6.4 &&
          (lbl - lrl > 100 && lbr - lrr < 25) && (lbt - lrt < 25 && lbbo - lrbo < 25) &&
          lHair < lLow - 15 && lRim > lHair && lSh < lLow && lDome < lLow;

        const smag = run2D(160, 100, 3, (x, y) => (y >= 47 && y <= 53 && x >= 10 && x <= 150) ? [0, 136, 255] : [28, 28, 30],
          { x: 18, y: 26, w: 124, h: 48, r: 24, blurSlot: 0, rim: 1, bezel: 8, refract: 3, chroma: 0 });
        let cmag = 0;
        for (let y = 78; y < 222; y++) { const [r, , b] = smag.at(57, y); if (b - r > 100) cmag++; }
        const hMag = cmag / 3;

        const szoom = run2D(160, 100, 3, (x, y) => (y >= 31.8 && y <= 32.8 && x >= 40 && x <= 120) ? [48, 209, 88] : [28, 28, 30],
          { x: 40, y: 30, w: 80, h: 40, r: 20, blurSlot: -0.18, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const zEdgeGR = szoom.at(240, 90)[1] - szoom.at(240, 90)[0];
        const zMidGR = szoom.at(240, 150)[1] - szoom.at(240, 150)[0];

        const v8Flags = {
          peaks: bestB >= 9.5 && bestB <= 12.5 && blueDx >= 0.33 && blueDx <= 1.50 && bestG >= 9.5 && bestG <= 12.5 && greyDx >= 0.33 && greyDx <= 1.50,
          h55: h55B >= 5.6 && h55B <= 6.4 && h55G >= 5.6 && h55G <= 6.4,
          split: bl - rl > 100 && br - rr < 25,
          zeroBlue: bt - rt < 25 && bbo - rbo < 25,
          dark3D: yDome < yLow && yRim > yDome && yRim > ySh && yHair < yRim,
          mono: monoOk,
          lightFull: lightOk,
          lightDiag: { lBestB: Number(lBestB.toFixed(2)), lDxB: Number(lDxB.toFixed(3)), lBestG: Number(lBestG.toFixed(2)), lDxG: Number(lDxG.toFixed(3)), lh55B: Number(lh55B.toFixed(2)), lh55G: Number(lh55G.toFixed(2)), l5: [lHair, lRim, lSh, lDome, lLow] },
          role0: hMag < 7.0 && zEdgeGR > 40 && zMidGR < 15,
        };
        const v8Ok = v8Flags.peaks && v8Flags.h55 && v8Flags.split && v8Flags.zeroBlue && v8Flags.dark3D && v8Flags.mono && v8Flags.lightFull && v8Flags.role0;
        pushVec('V8 slider 2D ROI (mirror/light-track/5pt/role0)', v8Ok,
          [Number(bestB.toFixed(2)), Number(blueDx.toFixed(3)), Number(bestG.toFixed(2)), Number(greyDx.toFixed(3)), Number(h55B.toFixed(2)), Number(h55G.toFixed(2)), Number(hMag.toFixed(2))],
          v8Ok ? 'peaks [10,12]@dx[0.67..1.33], h55 [5.6,6.4], lightFull, hMag<7' : JSON.stringify(v8Flags));
      }

      // V9: Switch ON 3x 3-row TIR + 2x phase-shift + Switch OFF right cap + Light Segmented Prism + half-press p=0.5/0.6/1.0
      {
        const sw = run2D(160, 100, 3, (x, y) => {
          const dx = Math.max(0, Math.abs(x - 80) - 17.5);
          const dy = Math.abs(y - 49.2);
          return (dx * dx + dy * dy <= 14 * 14) ? [48, 209, 88] : [28, 28, 30];
        }, { x: 61.4, y: 30.0, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const gr0 = sw.at(273, 90)[1] - sw.at(273, 90)[0];
        const gr1 = sw.at(273, 91)[1] - sw.at(273, 91)[0];
        const gr2 = sw.at(273, 92)[1] - sw.at(273, 92)[0];
        let cTop = -1, cBot = -1;
        for (let y = 96; y < 199; y++) {
          if (sw.at(273, y)[1] - sw.at(273, y)[0] > 60) { if (cTop < 0) cTop = y; cBot = y; }
        }
        const coreH = (cBot - cTop + 1) / 3, moat = (cTop - 92) / 3;
        const grTip = sw.at(360, 148)[1] - sw.at(360, 148)[0];

        const swHalfH = (p) => {
          const swh = run2D(160, 100, 3, null,
            { x: 61.4, y: 30.0, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: p, bezel: 9 * p, refract: 9 * p, chroma: 0 });
          let t = -1, b = -1;
          for (let y = 96; y < 199; y++) {
            if (swh.at(273, y)[1] - swh.at(273, y)[0] > 60) { if (t < 0) t = y; b = y; }
          }
          return (b - t + 1) / 3;
        };
        const h50 = swHalfH(0.5), h60 = swHalfH(0.6), h100 = coreH;
        const halfOk = h50 < 27.0 && h100 < h60 && h60 <= h50;

        let p2Ok = true;
        for (const yOff of [30.0, 30.25]) {
          const sw2 = run2D(160, 100, 2, (x, y) => {
            const dx = Math.max(0, Math.abs(x - 80) - 17.5);
            const dy = Math.abs(y - (yOff + 19.2));
            return (dx * dx + dy * dy <= 14 * 14) ? [48, 209, 88] : [28, 28, 30];
          }, { x: 61.4, y: yOff, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0 });
          let mass = 0;
          for (let y = 60; y <= 64; y++) { const [r, g] = sw2.at(182, y); if (g > r) mass += g - r; }
          if (mass <= 40) p2Ok = false;
        }

        const swOff = run2D(160, 100, 3, (x, y) => {
          const dx = Math.max(0, Math.abs(x - 80) - 17.5);
          const dy = Math.abs(y - 49.2);
          return (dx * dx + dy * dy <= 14 * 14) ? [90, 90, 96] : [28, 28, 30];
        }, { x: 39.4, y: 30.0, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const yCard = swOff.lumaAt(10, 10);
        const offOk = swOff.lumaAt(207, 148) > yCard + 15 && swOff.lumaAt(207, 92) > swOff.lumaAt(207, 102) &&
          swOff.lumaAt(291, 148) > yCard + 10 && swOff.lumaAt(288, 148) > yCard + 10 && swOff.lumaAt(285, 148) > yCard + 10;

        const seg = run2D(160, 100, 3, () => [255, 255, 255],
          { x: 25, y: 27, w: 110, h: 45, r: 22.5, blurSlot: -48, rim: 1, bezel: 9, refract: 9, chroma: 0.04 });
        const cyan = seg.at(240, 213)[2] - seg.at(240, 213)[0];
        const cyanTop = seg.at(240, 84)[2] - seg.at(240, 84)[0];
        const amber = seg.at(78, 148)[0] - seg.at(78, 148)[2];

        const segTxtBg = (x, y) => (x >= 72 && x <= 88 && y >= 45 && y <= 54) ? [0, 0, 0] : [255, 255, 255];
        const segTxtC1 = run2D(160, 100, 3, segTxtBg,
          { x: 25, y: 27, w: 110, h: 45, r: 22.5, blurSlot: -48, rim: 1, bezel: 9, refract: 9, chroma: 0.04 });
        const segTxtC0 = run2D(160, 100, 3, null,
          { x: 25, y: 27, w: 110, h: 45, r: 22.5, blurSlot: -48, rim: 1, bezel: 9, refract: 9, chroma: 0.0 });
        let maxTxtDiff = 0;
        for (let ty = 132; ty <= 165; ty++) {
          for (let tx = 210; tx <= 270; tx++) {
            const c1 = segTxtC1.at(tx, ty), c0 = segTxtC0.at(tx, ty);
            const d = Math.max(Math.abs(c1[0] - c0[0]), Math.abs(c1[1] - c0[1]), Math.abs(c1[2] - c0[2]));
            if (d > maxTxtDiff) maxTxtDiff = d;
          }
        }

        const tabBgEmpty = (x, y) => {
          const dx = Math.max(0, Math.abs(x - 80) - 48);
          const dy = Math.abs(y - 50);
          return (dx * dx + dy * dy <= 22 * 22) ? [42, 42, 48] : [16, 16, 20];
        };
        const tabBgIcon = (x, y) => {
          if (x >= 109.0 && x <= 111.0 && y >= 28.0 && y <= 72.0) return [255, 149, 0];
          return tabBgEmpty(x, y);
        };
        const tabBgLip = (x, y) => {
          if (x >= 115.2 && x <= 116.2 && y >= 45.0 && y <= 55.0) return [255, 149, 0];
          return tabBgEmpty(x, y);
        };
        const tabEmpty = run2D(160, 100, 3, tabBgEmpty,
          { x: 30, y: 25, w: 88, h: 50, r: 25, blurSlot: -64, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const tabIcon = run2D(160, 100, 3, tabBgIcon,
          { x: 30, y: 25, w: 88, h: 50, r: 25, blurSlot: -64, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const tabLip = run2D(160, 100, 3, tabBgLip,
          { x: 30, y: 25, w: 88, h: 50, r: 25, blurSlot: -64, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const c1 = tabIcon.at(349, 150), c0 = tabEmpty.at(349, 150), c2 = tabLip.at(349, 150);
        const ghostDelta = Math.abs(c1[0] - c0[0]) + Math.abs(c1[1] - c0[1]) + Math.abs(c1[2] - c0[2]);
        const lipDelta = Math.abs(c2[0] - c0[0]) + Math.abs(c2[1] - c0[1]) + Math.abs(c2[2] - c0[2]);
        const g1x = tabIcon.at(349, 87), g0x = tabEmpty.at(349, 87);
        const gate0SameX = Math.abs(g1x[0] - g0x[0]) + Math.abs(g1x[1] - g0x[1]) + Math.abs(g1x[2] - g0x[2]);
        const g1c = tabIcon.at(311, 87), g0c = tabEmpty.at(311, 87);
        const gate0InCap = Math.abs(g1c[0] - g0c[0]) + Math.abs(g1c[1] - g0c[1]) + Math.abs(g1c[2] - g0c[2]);

        // Role 4 strictly monotonic: empty vs bar A/B luma diff across the outer edge (d=0..4pt, px_x=96..108)
        const tabNgGlass = { x: 32, y: 18, w: 95, h: 63.5, r: 31.75, blurSlot: -64, rim: 1, bezel: 9, refract: 9, chroma: 0 };
        const tabNg0 = run2D(160, 100, 3, () => [246, 244, 240], tabNgGlass);
        const ngEmptyL = [];
        for (let gx = 96; gx <= 108; gx++) ngEmptyL.push(tabNg0.lumaAt(gx, 149));
        const tabNg = run2D(160, 100, 3, (x, y) => (x >= 37.0 && x <= 38.5 && y >= 18.0 && y <= 81.5) ? [90, 90, 90] : [246, 244, 240], tabNgGlass);
        const ngBarL = tabNg.lumaAt(114, 149);
        let ngGhost = 0, ngCleanL = 255;
        for (let gx = 96; gx <= 108; gx++) {
          const lb = tabNg.lumaAt(gx, 149);
          ngGhost = Math.max(ngGhost, Math.abs(lb - ngEmptyL[gx - 96]));
          if (gx >= 99) ngCleanL = Math.min(ngCleanL, lb);
        }
        const ngOk = ngBarL < 130 && ngGhost <= 2 && ngCleanL > 220;

        // Role 4 dark clarity: 62pt droplet over a dark 50pt bar (6pt overhang stays clear, no dead-black side ring)
        const tabDk = run2D(160, 100, 3, (x, y) => {
          const dx = Math.max(0, Math.abs(x - 80) - 45);
          const dy = Math.abs(y - 50);
          return (dx * dx + dy * dy <= 25 * 25) ? [55, 57, 60] : [25, 27, 30];
        }, { x: 35, y: 19, w: 90, h: 62, r: 31, blurSlot: -64, rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const dkTopL = tabDk.lumaAt(240, 66), dkBotL = tabDk.lumaAt(240, 234);
        const dkLeftL = tabDk.lumaAt(106, 150), dkRightL = tabDk.lumaAt(373, 150);
        const dkOk = dkTopL < 55 && dkBotL < 55 && dkLeftL >= 42 && dkRightL >= 42;

        const segScaleBg = (x, y) => {
          if (x >= 78 && x <= 82 && y >= 43.5 && y <= 55.5) return [0, 0, 0];
          const dx = Math.max(0, Math.abs(x - 80) - 48);
          const dy = Math.abs(y - 49.5);
          return (dx * dx + dy * dy <= 17 * 17) ? [195, 195, 198] : [255, 255, 255];
        };
        const segScale = run2D(160, 100, 3, segScaleBg,
          { x: 25, y: 27, w: 110, h: 45, r: 22.5, blurSlot: -48, rim: 1, bezel: 9, refract: 9, chroma: 0.04 });
        let segStrokeSpan = 0;
        for (let sy = 110; sy <= 190; sy++) {
          if (segScale.lumaAt(240, sy) < 120) segStrokeSpan++;
        }
        const segRingL = segScale.lumaAt(240, 105);
        const segTrackL = segScale.lumaAt(240, 116);
        const segScaleOk = segStrokeSpan >= 35 && segStrokeSpan <= 37 && segRingL >= 225 && segTrackL <= 210 && (segRingL - segTrackL) >= 20;

        const v9Ok = gr0 < 15 && gr1 > 60 && gr2 < 15 && coreH >= 20 && coreH <= 22.5 && moat >= 6.5 &&
          grTip < 15 && p2Ok && offOk && cyan >= 10 && cyanTop >= 10 && amber >= 20 && maxTxtDiff === 0 && ghostDelta === 0 && lipDelta >= 80 && gate0SameX === 0 && gate0InCap === 0 && ngOk && dkOk && halfOk && segScaleOk;
        pushVec('V9 switch ON/OFF/half, light segmented & role4 tab 2D ROI', v9Ok,
          [gr0, gr1, gr2, Number(coreH.toFixed(2)), cyan, cyanTop, amber, maxTxtDiff, ghostDelta, lipDelta, gate0SameX, gate0InCap, ngBarL, Number(ngGhost.toFixed(1)), Number(ngCleanL.toFixed(1)), Number(dkTopL.toFixed(1)), Number(dkBotL.toFixed(1)), Number(dkLeftL.toFixed(1)), Number(dkRightL.toFixed(1)), Number(h50.toFixed(2)), segStrokeSpan, segRingL, segTrackL],
          'rows<15/>60/<15, core [20,22.5], moat>=6.5, cyan/top>=10, amber>=20, txtDiff=0, ghostDelta=0, lipDelta>=80, gate0=0, ngBar<130, ngGhost<=2, ngClean>220, dkTop/Bot<55, dkSide>=42, segSpan[35..37], ring>=225/track<=210');
      }

      // V9-Tab-Zoom-Edge-Visible: Role 4 tab droplet at lensZoom=1.16 keeps the centre magnified while the
      // outer band (inward < 0.22 * halfMinor) samples the backdrop unzoomed, so the bar boundary under the
      // overhang stays fully visible (bit-identical to lensZoom=1.0 there).
      {
        const zBg = (x, y) => {
          if (x >= 72 && x <= 76 && y >= 40 && y <= 60) return [20, 20, 24];
          if (y >= 71.0 && y <= 72.0) return [20, 20, 24];
          return [246, 244, 240];
        };
        const zGlass = (zoom) => ({ x: 30, y: 25, w: 88, h: 50, r: 25, blurSlot: -(64 + zoom), rim: 1, bezel: 9, refract: 9, chroma: 0 });
        const z0 = run2D(160, 100, 3, zBg, zGlass(0));
        const z1 = run2D(160, 100, 3, zBg, zGlass(0.16));
        // Outer band: bottom 5pt (y 70..75pt) and left 5pt (x 30..35pt) of the droplet.
        let edgeDiff = 0;
        const band = (x0, x1, y0, y1) => {
          for (let py = y0; py < y1; py++) {
            for (let px = x0; px < x1; px++) {
              const a = z0.at(px, py), b = z1.at(px, py);
              edgeDiff = Math.max(edgeDiff, Math.abs(a[0] - b[0]), Math.abs(a[1] - b[1]), Math.abs(a[2] - b[2]));
            }
          }
        };
        band(150, 300, 210, 225);
        band(90, 105, 120, 180);
        // Bar boundary still visible in the overhang under zoom.
        let barMin = 255;
        for (let py = 210; py < 220; py++) barMin = Math.min(barMin, z1.lumaAt(222, py));
        // Centre stays magnified: dark stripe span along the centre row grows by ~1.16x.
        const span = (img) => { let n = 0; for (let px = 180; px < 264; px++) if (img.lumaAt(px, 150) < 120) n++; return n; };
        const s0 = span(z0), s1 = span(z1);
        const zEdgeOk = edgeDiff === 0 && barMin < 120 && s1 > s0 && s1 >= Math.round(s0 * 1.08);
        pushVec('V9-Tab-Zoom-Edge-Visible (role4 lensZoom=1.16: centre magnified, overhang unzoomed)', zEdgeOk,
          [edgeDiff, Number(barMin.toFixed(1)), s0, s1],
          'edgeDiff==0, barMin<120, span1>=1.08*span0');
      }

      // V9-Tab-Wide-Dispersion: Role 4 over vertical dark strokes reaching under its top lip. At chroma 0.04 the lip
      // parts colours by a hair; at 0.16 (tab_lens_dispersion) it enters the lifted-lens dispersion branch: many times
      // more coloured pixels along the top lip, zero in the lens interior, zero outside the lens, and a single stroke's
      // yellow copies appear only to its left while cyan copies appear only to its right.
      {
        const bgStrokes = (x, y) => {
          if (y >= 1.5 && y <= 12.0) {
            for (let k = 0; k < 12; k++) {
              const sx = 45.0 + k * 6.0;
              if (x >= sx && x <= sx + 1.0) return [26, 26, 26];
            }
          }
          return [246, 244, 240];
        };
        const bgSingle = (x, y) => (y >= 1.5 && y <= 12.0 && x >= 80.0 && x <= 81.0) ? [26, 26, 26] : [246, 244, 240];
        const mkGlass = (chroma) => ({ x: 35, y: 9, w: 90, h: 62, r: 31, blurSlot: -64.0, rim: 1, bezel: 13.5, refract: 13.5, chroma });
        const d0 = run2D(160, 100, 3, bgStrokes, mkGlass(0.04));
        const d1 = run2D(160, 100, 3, bgStrokes, mkGlass(0.16));
        const d2 = run2D(160, 100, 3, bgSingle, mkGlass(0.16));
        const spread = (c) => Math.max(c[0], c[1], c[2]) - Math.min(c[0], c[1], c[2]);
        const lip = [0, 0], mid = [0, 0];
        let midDiff = 0, outDiff = 0;
        for (const [idx, img] of [[0, d0], [1, d1]]) {
          for (let py = 27; py < 45; py++) for (let px = 126; px < 354; px++) if (spread(img.at(px, py)) >= 48) lip[idx]++;
          for (let py = 84; py < 156; py++) for (let px = 180; px < 300; px++) if (spread(img.at(px, py)) >= 48) mid[idx]++;
        }
        for (let py = 84; py < 156; py++) for (let px = 180; px < 300; px++) {
          const a = d0.at(px, py), b = d1.at(px, py);
          for (let ch = 0; ch < 3; ch++) midDiff = Math.max(midDiff, Math.abs(a[ch] - b[ch]));
        }
        for (let py = 0; py < 21; py++) for (let px = 0; px < d0.w; px++) {
          const a = d0.at(px, py), b = d1.at(px, py);
          for (let ch = 0; ch < 3; ch++) outDiff = Math.max(outDiff, Math.abs(a[ch] - b[ch]));
        }
        const side = [0, 0, 0, 0];
        for (let py = 33; py < 42; py++) for (let px = 222; px < 261; px++) {
          const c = d2.at(px, py);
          const yellow = c[2] + 30 <= Math.min(c[0], c[1]) ? 1 : 0;
          const cyan = c[0] + 30 <= Math.min(c[1], c[2]) ? 1 : 0;
          side[px < 241 ? 0 : 2] += yellow;
          side[px < 241 ? 1 : 3] += cyan;
        }
        const dispOk = lip[1] >= 150 && lip[1] >= 3 * lip[0] && mid[0] === 0 && mid[1] === 0 &&
          midDiff <= 2 && outDiff === 0 && side[0] >= 20 && side[1] === 0 && side[2] === 0 && side[3] >= 20;
        pushVec('V9-Tab-Wide-Dispersion (role4 chroma=0.16: lip prism, crystal interior, yellow-left/cyan-right)', dispOk,
          [lip[0], lip[1], mid[0], mid[1], midDiff, outDiff, ...side],
          'lip1>=150 & >=3*lip0, mid==0, midDiff<=2, outDiff==0, side=[>=20,0,0,>=20]');
      }

      // V10: Regular Glass Light AA & Dark Rim Gate (@2x, R=24pt)
      {
        gl.uniform2f(u('u_glight'), 1.0, 0.0);
        const lumaF = (res, x, y) => {
          const [r, g, b] = res.at(x, y);
          return 0.2126 * r + 0.7152 * g + 0.0722 * b;
        };
        const regL = run2D(160, 120, 2, () => [242, 240, 236], {
          x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 2.1,
          col: [253 / 255, 252 / 255, 253 / 255, 103 / 255],
          rim: 0.6, bezel: 14, refract: 18, chroma: 0.06,
        });
        const masses = [];
        const bgL = 0.2126 * 242 + 0.7152 * 240 + 0.0722 * 236;
        for (let py = 44; py <= 84; py++) {
          let mass = 0;
          for (let px = 200; px <= 284; px++) {
            const l = lumaF(regL, px, py);
            if (l < bgL) mass += bgL - l;
          }
          masses.push(mass / 2.0);
        }
        let maxD2 = 0;
        for (let k = 1; k < masses.length - 1; k++) {
          const d2 = Math.abs(masses[k - 1] - 2 * masses[k] + masses[k + 1]);
          if (d2 > maxD2) maxD2 = d2;
        }
        let sideMin = 1e9;
        for (let sx = 270; sx <= 284; sx++) {
          const l = lumaF(regL, sx, 120);
          if (l < sideMin) sideMin = l;
        }
        const lightOuterTop = lumaF(regL, 160, 39);
        const lightTop = lumaF(regL, 160, 40);
        const lightMid = lumaF(regL, 160, 120);
        const regD = run2D(160, 120, 2, () => [28, 28, 30], {
          x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 2.1,
          col: [32 / 255, 32 / 255, 32 / 255, 103 / 255],
          rim: 0.6, bezel: 14, refract: 18, chroma: 0.06,
        });
        const ydMid = lumaF(regD, 160, 120), ydTop = lumaF(regD, 160, 40);
        let h1 = 2166136261 >>> 0, h2 = 5381 >>> 0;
        for (let ry = 38; ry <= 122; ry++) {
          for (let rx = 160; rx <= 283; rx++) {
            const px4 = regD.rgbaAt(rx, ry);
            for (let ch = 0; ch < 4; ch++) {
              h1 = Math.imul(h1 ^ px4[ch], 16777619) >>> 0;
              h2 = (Math.imul(h2, 33) ^ px4[ch]) >>> 0;
            }
          }
        }
        const v10DarkHashOk = (h1 === 2429946954 && h2 === 3477172240);
        const v10Ok = maxD2 <= 14.0 && sideMin >= 150.0 && sideMin <= 176.0 &&
          lightOuterTop <= lightMid - 15.0 && lightTop >= lightMid && ydTop > ydMid + 5.0 && v10DarkHashOk;
        pushVec('V10 regular glass Light AA & Dark ROI RGBA8 exact (@2x, R=24)', v10Ok,
          [Number(maxD2.toFixed(2)), Number(sideMin.toFixed(1)), Number(lightOuterTop.toFixed(1)), Number(lightTop.toFixed(1)), Number(lightMid.toFixed(1)), Number(ydTop.toFixed(1)), Number(ydMid.toFixed(1)), h1, h2],
          'lightD2<=14, sideMin [150,176], outerTop<=mid-15, top>=mid, darkTop>darkMid+5, darkROI=(2429946954,3477172240) max_abs_diff==0');
      }

      // V11: 3D Slim Bevel Wall & Curved-Cap AA Gate (V11-AA, V11-Wall, V11-Top)
      {
        const lumaF = (res, x, y) => {
          const [r, g, b] = res.at(x, y);
          return 0.2126 * r + 0.7152 * g + 0.0722 * b;
        };
        const arcD2 = (res, x0, x1, y0, y1) => {
          const mins = [];
          for (let py = y0; py <= y1; py++) {
            let rm = 1e9;
            for (let px = x0; px <= x1; px++) {
              const l = lumaF(res, px, py);
              if (l < rm) rm = l;
            }
            mins.push(rm);
          }
          let md = 0;
          for (let k = 1; k < mins.length - 1; k++) {
            const d2 = Math.abs(mins[k - 1] - 2 * mins[k] + mins[k + 1]);
            if (d2 > md) md = d2;
          }
          return md;
        };
        let v11Ok = true;
        const v11Summary = {};
        for (const dark of [true, false]) {
          const bg = dark ? [28, 28, 30] : [255, 255, 255];
          const tr = dark ? [48, 209, 88] : [52, 199, 89];
          const swBg = (x, y) => {
            const dx = Math.max(0, Math.abs(x - 50) - 17.5);
            const dy = Math.abs(y - 32);
            return (dx * dx + dy * dy <= 14 * 14) ? tr : bg;
          };
          const sw3 = run2D(120, 65, 3, swBg, {
            x: 31.58, y: 12.8, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0,
          });
          // Verify run2D blitted the real green track outside the left cap (not flat bg0)
          const [outR, outG] = sw3.at(88, 96);
          const bgBlitOk = (outG - outR) > 100;
          const d2L3 = arcD2(sw3, 89, 109, 66, 125);
          const d2R3 = arcD2(sw3, 259, 281, 66, 125);
          const lim3 = dark ? 10.0 : 12.0;
          let rDeepX = 272, rDeepL = 1e9;
          for (let sx = 266; sx <= 274; sx++) {
            const l = lumaF(sw3, sx, 96);
            if (l < rDeepL) { rDeepL = l; rDeepX = sx; }
          }
          const [rrD, rgD] = sw3.at(rDeepX, 96);
          const l1 = lumaF(sw3, rDeepX - 1, 96), l2 = lumaF(sw3, rDeepX - 2, 96), l3 = lumaF(sw3, rDeepX - 3, 96), l4 = lumaF(sw3, rDeepX - 4, 96);
          const wallOk = dark
            ? (rDeepL <= 14.0 && (rgD - rrD) <= 12 && l1 >= rDeepL && l2 >= l1 && l3 >= l2)
            : (rDeepL >= 170.0 && rDeepL <= 205.0 && l1 >= rDeepL && l2 >= l1 && l3 >= l2 && l4 >= l3 && l4 >= 230.0);
          let emeraldOk = false;
          for (let lx = 93; lx <= 99; lx++) {
            const [lr, lg] = sw3.at(lx, 96);
            if (lg - lr >= 90 && lg >= 125 && lg <= 165) emeraldOk = true;
          }
          let hornOk = true;
          let prevHorn = 0.0;
          for (const dx of [6, 8, 10, 12, 14, 16, 18, 20]) {
            const pc = Math.round((31.58 + dx) * 3.0);
            const rem = Math.max(0.0, 19.2 - dx);
            const dyc = Math.sqrt(19.2 * 19.2 - rem * rem);
            const y0 = Math.round((32.0 - dyc + 1.0) * 3.0);
            let best = 0, cur = 0;
            for (let py = y0; py < 96; py++) {
              const [hr, hg] = sw3.at(pc, py);
              if (hg - hr < 26) { cur++; if (cur > best) best = cur; } else cur = 0;
            }
            const moat = best / 3.0;
            if (dx === 6 || dx === 8) { if (moat !== 0.0) hornOk = false; }
            else if (dx === 10) { if (moat < 1.5 || moat > 4.5) hornOk = false; }
            else { if (moat < prevHorn - 0.35 || moat > prevHorn + 3.5) hornOk = false; if (dx === 20 && moat < 7.0) hornOk = false; }
            prevHorn = moat;
          }
          let centerOk = true;
          if (dark) {
            const swG = run2D(120, 65, 3, () => [48, 209, 88], {
              x: 31.58, y: 12.8, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0,
            });
            const [cr, cg, cb] = swG.at(184, 96);
            centerOk = Math.abs(cr - 57) <= 2 && Math.abs(cg - 218) <= 2 && Math.abs(cb - 97) <= 2;
            v11Summary.centerGreen = [cr, cg, cb];
          }
          const sw2 = run2D(120, 65, 2, swBg, {
            x: 31.58, y: 12.8, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0,
          });
          const d2L2 = arcD2(sw2, 58, 74, 44, 83);
          const d2R2 = arcD2(sw2, 170, 188, 44, 83);
          const lim2 = dark ? 12.0 : 14.0;
          const tag = dark ? 'dark' : 'light';
          v11Summary[tag] = {
            d2_3x: [Number(d2L3.toFixed(2)), Number(d2R3.toFixed(2))],
            d2_2x: [Number(d2L2.toFixed(2)), Number(d2R2.toFixed(2))],
            rDeepL: Number(rDeepL.toFixed(1)),
            bgBlitOk, wallOk, emeraldOk, hornOk, centerOk,
          };
          if (!(bgBlitOk && d2L3 <= lim3 && d2R3 <= lim3 && d2L2 <= lim2 && d2R2 <= lim2 && wallOk && emeraldOk && hornOk && centerOk)) v11Ok = false;

          for (const off of [5.00, 5.20]) {
            const th = 38.4 - 2.0 * off;
            const trR = th * 0.5;
            const topBg = (x, y) => {
              const dx = Math.max(0, Math.abs(x - 50) - (31.5 - trR));
              const dy = Math.abs(y - (21.0 + 19.2));
              return (dx * dx + dy * dy <= trR * trR) ? tr : bg;
            };
            const t3 = run2D(120, 70, 3, topBg, {
              x: 31.4, y: 21.0, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0,
            });
            const gr0 = t3.at(183, 63)[1] - t3.at(183, 63)[0];
            const gr1 = t3.at(183, 64)[1] - t3.at(183, 64)[0];
            const gr2 = t3.at(183, 65)[1] - t3.at(183, 65)[0];
            const l0 = lumaF(t3, 183, 63), l2t = lumaF(t3, 183, 65);
            const top3Ok = dark
              ? (gr0 < 15 && l0 <= 35 && gr1 >= 100 && gr2 < 15 && l2t >= 75)
              : (gr0 < 15 && l0 >= 180 && l0 <= 215 && gr1 >= 95 && gr2 < 15 && l2t >= 245);
            const t2 = run2D(120, 70, 2, topBg, {
              x: 31.4, y: 21.0, w: 59.2, h: 38.4, r: 19.2, blurSlot: -32, rim: 1, bezel: 9, refract: 9, chroma: 0,
            });
            const g21 = t2.at(122, 43)[1] - t2.at(122, 43)[0];
            const g22 = t2.at(122, 44)[1] - t2.at(122, 44)[0];
            const top2Ok = g21 >= 70 && g22 < 15;
            if (!(top3Ok && top2Ok)) {
              v11Ok = false;
              v11Summary[tag + '_top_' + off] = { gr0, l0: Number(l0.toFixed(1)), gr1, gr2, l2t: Number(l2t.toFixed(1)), g21, g22 };
            }
          }
        }
        // V11-Frost-Continuity: Switch ON continuous frost sweep (0.0 -> 0.0001 -> 0.00011 -> 0.01 -> 0.05 -> 0.10 -> 0.13 -> 0.30)
        {
          const swDarkBg = (x, y) => {
            const dx = Math.max(0, Math.abs(x - 50) - 17.5);
            const dy = Math.abs(y - 32);
            return (dx * dx + dy * dy <= 14 * 14) ? [48, 209, 88] : [28, 28, 30];
          };
          const drawFrost = (f, initBg) => {
            const active = f > 0.0001;
            const aFrac = active ? 0.94 * f : 0.0;
            const blurSlot = aFrac <= 0.12 ? -32.0 : Math.max(0.01, 14.0 * ((aFrac - 0.12) / 0.88) * 0.5);
            const refr = active ? 9.0 * (1.0 - 0.55 * f) : 9.0;
            const trgb = active ? 1.0 + (240.0 / 255.0 - 1.0) * (0.5 * f) : 1.0;
            const ta = Math.round(aFrac * 255.0) / 255.0;
            return run2D(120, 65, 3, initBg ? swDarkBg : null, {
              x: 31.58, y: 12.8, w: 59.2, h: 38.4, r: 19.2, blurSlot,
              col: [trgb, trgb, trgb, ta], rim: 1, bezel: 9, refract: refr, chroma: 0,
            });
          };
          const roiDiff = (a, b) => {
            let md = 0;
            for (let py = 38; py <= 154; py++) {
              for (let px = 95; px <= 272; px++) {
                const c1 = a.at(px, py), c0 = b.at(px, py);
                md = Math.max(md, Math.abs(c1[0] - c0[0]), Math.abs(c1[1] - c0[1]), Math.abs(c1[2] - c0[2]));
              }
            }
            return md;
          };
          const meanL = (res, x0, x1, y0, y1) => {
            let s = 0, n = 0;
            for (let py = y0; py <= y1; py++)
              for (let px = x0; px <= x1; px++) { s += lumaF(res, px, py); n++; }
            return s / n;
          };
          const b0 = drawFrost(0.0, true);
          drawFrost(0.0001, false);
          const b00011 = drawFrost(0.00011, false);
          drawFrost(0.01, false);
          drawFrost(0.05, false);
          const b10 = drawFrost(0.10, false);
          const b127 = drawFrost(0.127, false);
          const b128 = drawFrost(0.128, false);
          const b13 = drawFrost(0.13, false);
          const b30 = drawFrost(0.30, false);
          const dEps = roiDiff(b0, b00011);
          const dBlur = roiDiff(b127, b128);
          const dCross = roiDiff(b10, b13);
          const ml10 = meanL(b10, 95, 272, 38, 154), ml13 = meanL(b13, 95, 272, 38, 154);
          const ml0Roi = meanL(b0, 95, 272, 38, 154), ml30Roi = meanL(b30, 95, 272, 38, 154);
          const frostOk = dEps <= 2 && dBlur <= 8 && dCross <= 90 && Math.abs(ml13 - ml10) < 15.0 && ml30Roi > ml0Roi + 15.0;
          v11Summary.frost = { dEps, dBlur, dCross, dMeanL: Number(Math.abs(ml13 - ml10).toFixed(1)), ml0Roi: Number(ml0Roi.toFixed(1)), ml30Roi: Number(ml30Roi.toFixed(1)), frostOk };
          if (!frostOk) v11Ok = false;
        }
        pushVec('V11 3D slim bevel wall, curved-cap AA & frost continuity (V11-AA/Wall/Top/Frost)', v11Ok,
          [
            v11Summary.dark.d2_3x[0], v11Summary.dark.d2_3x[1],
            v11Summary.light.d2_3x[0], v11Summary.light.d2_3x[1],
            v11Summary.dark.d2_2x[0], v11Summary.dark.d2_2x[1],
            v11Summary.light.d2_2x[0], v11Summary.light.d2_2x[1],
            v11Summary.dark.rDeepL, v11Summary.light.rDeepL,
            v11Summary.frost.dEps, v11Summary.frost.dBlur, v11Summary.frost.dCross,
          ],
          v11Ok ? '3x<=10/12, 2x<=12/14, wall+emerald, top 5.00/5.20pt, frost dEps<=2 dBlur<=8 dCross<=90' : JSON.stringify(v11Summary));
      }

      // V12-Unified-Overlay: Light 0xFDFCFD80 bright-bg chroma + top rim, 0xFF uniformity, gray monotonicity, ctrl 0-diff
      {
        const lumaF = (res, x, y) => {
          const [r, g, b] = res.at(x, y);
          return 0.2126 * r + 0.7152 * g + 0.0722 * b;
        };
        const bubbleBg = () => [211, 232, 253];
        const bf = run2D(160, 120, 2, bubbleBg, {
          x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 14.0,
          col: [253 / 255, 252 / 255, 253 / 255, 128 / 255], rim: 0.6, bezel: 20, refract: 16, chroma: 0.0,
        });
        const [cr, , cb] = bf.at(160, 88);
        const centerChroma = cb - cr;
        const topL = lumaF(bf, 160, 40);
        const centerL = lumaF(bf, 160, 88);
        const ff = run2D(160, 120, 2, null, {
          x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 14.0,
          col: [253 / 255, 252 / 255, 253 / 255, 1.0], rim: 0.6, bezel: 20, refract: 16, chroma: 0.0,
        });
        const dLff = Math.abs(lumaF(ff, 160, 40) - lumaF(ff, 160, 88));
        const g60 = run2D(160, 120, 2, () => [153, 153, 153], {
          x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 14.0,
          col: [253 / 255, 252 / 255, 253 / 255, 128 / 255], rim: 0.6, bezel: 20, refract: 16, chroma: 0.0,
        });
        const g72 = run2D(160, 120, 2, () => [184, 184, 184], {
          x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 14.0,
          col: [253 / 255, 252 / 255, 253 / 255, 128 / 255], rim: 0.6, bezel: 20, refract: 16, chroma: 0.0,
        });
        const lG60 = lumaF(g60, 160, 88);
        const lG72 = lumaF(g72, 160, 88);
        const satBlue = () => [60, 120, 210];
        const ctrlMaxDiff = (col, bgFn) => {
          const r6 = run2D(160, 120, 2, bgFn, { x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 1.2, col, rim: 0.6, bezel: 14, refract: 20, chroma: 0.06 });
          const r0 = run2D(160, 120, 2, null, { x: 20, y: 20, w: 120, h: 80, r: 24, blurSlot: 1.2, col, rim: 0.6, bezel: 14, refract: 20, chroma: 0.0 });
          let md = 0;
          for (let py = 40; py <= 200; py++) {
            for (let px = 40; px <= 280; px++) {
              const p6 = r6.at(px, py), p0 = r0.at(px, py);
              for (let c = 0; c < 3; c++) md = Math.max(md, Math.abs(p6[c] - p0[c]));
            }
          }
          return md;
        };
        const dL85 = ctrlMaxDiff([253 / 255, 252 / 255, 253 / 255, 133 / 255], bubbleBg);
        const dLAB = ctrlMaxDiff([253 / 255, 252 / 255, 253 / 255, 171 / 255], bubbleBg);
        const dDAB = ctrlMaxDiff([32 / 255, 32 / 255, 32 / 255, 171 / 255], satBlue);
        const v12Ok = centerChroma >= 12 && (topL - centerL) >= 4.0 && dLff <= 3.0 && lG72 >= lG60 + 2.0 && dL85 === 0 && dLAB === 0 && dDAB === 0;
        pushVec('V12-Unified-Overlay (0x80 chroma/rim/mono, 0xFF, ctrl 0-diff)', v12Ok,
          [centerChroma, Number((topL - centerL).toFixed(1)), Number(dLff.toFixed(2)), Number(lG60.toFixed(1)), Number(lG72.toFixed(1)), dL85, dLAB, dDAB],
          '0x80 B-R>=12 dRim>=4 L72>=L60+2, 0xFF |dL|<=3, ctrlDiff=(0,0,0)');
      }

      // V13: Light adaptive glass opacity (AD_FS + FS(ONE_KIND=13) + FS(ONE_KIND=10)):
      // half-dark wide capsule at 0x67 inverts left ink bright; raising tint_a to 0.522/0.752/0.913 on the same slot
      // keeps left ink dark on bright frosted glass; returning to 0x67 restores bright inversion;
      // full-dark at 0.752 and 0x67->0.913 snap stays light frosted glass + dark ink.
      {
        const adItem = programs.find((p) => p.name === 'AD_FS');
        const inkItem = programs.find((p) => p.name === 'FS(ONE_KIND=10)');
        const adP = mkProg(adItem);
        const inkP = mkProg(inkItem);
        const adT = [gl.createTexture(), gl.createTexture()];
        const adF = [gl.createFramebuffer(), gl.createFramebuffer()];
        for (let i = 0; i < 2; i++) {
          gl.bindTexture(gl.TEXTURE_2D, adT[i]);
          gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 16, 1);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
          gl.bindFramebuffer(gl.FRAMEBUFFER, adF[i]);
          gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, adT[i], 0);
          gl.clearColor(0, 0, 0, 0);
          gl.clear(gl.COLOR_BUFFER_BIT);
        }
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        let adC = 0;

        const W3 = 800, H3 = 600, S3 = 2.0, wPt = 400.0, hPt = 300.0;
        canvas.width = W3;
        canvas.height = H3;

        const runAdCase = (darkW, tintA, isNew, isInverting = true) => {
          // Upload backdrop texture (top-down matching u_map = (1/wPt, 1/hPt, 0, 0))
          const bgBuf = new Uint8Array(W3 * H3 * 4);
          const darkPx = Math.round(darkW * S3);
          for (let py = 0; py < H3; py++) {
            for (let px = 0; px < W3; px++) {
              const i = (py * W3 + px) * 4;
              if (px < darkPx) { bgBuf[i] = 20; bgBuf[i + 1] = 20; bgBuf[i + 2] = 24; bgBuf[i + 3] = 255; }
              else { bgBuf[i] = 255; bgBuf[i + 1] = 255; bgBuf[i + 2] = 255; bgBuf[i + 3] = 255; }
            }
          }
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, W3, H3, 0, gl.RGBA, gl.UNSIGNED_BYTE, bgBuf);

          // Step 1: Run AD_FS into adF[nxt] slot 0 for capsule center=(200,150) half=(160,22)
          const cur = adC, nxt = 1 - cur;
          gl.disable(gl.BLEND);
          gl.bindFramebuffer(gl.FRAMEBUFFER, adF[nxt]);
          gl.viewport(0, 0, 16, 1);
          gl.useProgram(adP);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.uniform1i(gl.getUniformLocation(adP, 'u_bd'), 0);
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, adT[cur]);
          gl.uniform1i(gl.getUniformLocation(adP, 'u_prev'), 1);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_box'), 200.0, 150.0, 160.0, 22.0);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_param'), -tintA, (isNew ? 1.0 : 0.0) + (isInverting ? 4.0 : 0.0), 1.0 / 60.0, 0.0);
          gl.drawArrays(gl.TRIANGLES, 0, 3);
          const adPx = new Uint8Array(4);
          gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, adPx);
          const adTVal = (adPx[0] * 256 + adPx[1]) / 65535.0;
          adC = nxt;

          // Step 2: Blit backdrop to default framebuffer
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          gl.viewport(0, 0, W3, H3);
          gl.useProgram(bgProg);
          gl.disable(gl.BLEND);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.uniform1i(bgTexLoc, 0);
          gl.drawArrays(gl.TRIANGLES, 0, 6);

          // Step 3: Draw light adaptive glass capsule (kind 6)
          gl.useProgram(prog);
          gl.enable(gl.BLEND);
          gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.activeTexture(gl.TEXTURE4);
          gl.bindTexture(gl.TEXTURE_2D, adT[adC]);
          gl.uniform1i(u('u_bd'), 0);
          gl.uniform1i(u('u_ad'), 4);
          gl.uniform1i(u('u_ad_n'), 1);
          gl.uniform4f(u('u_ad_box[0]'), 200.0, 150.0, 160.0, 22.0);
          gl.uniform2f(u('u_vp'), wPt, hPt);
          gl.uniform2f(u('u_origin'), 0.0, 0.0);
          gl.uniform1f(u('u_scale'), S3);
          gl.uniform1f(u('u_top'), H3);
          gl.uniform4f(u('u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
          gl.uniform4f(u('u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
          va4(0, 40.0, 128.0, 320.0, 44.0);
          va4(1, 22.0, 6.0, isInverting ? -1.0 : 1.0, 2.0);
          va4(2, 253 / 255, 252 / 255, 253 / 255, tintA);
          va4(3, 0.0, 14.0, -1.0, 1.0);
          va4(4, 0.0, 0.0, 1e9, 1e9);
          va4(5, -1.0, 0.0, 0.0, 0.0);
          va4(9, 22.0, 22.0, 22.0, 22.0);
          gl.drawArrays(gl.TRIANGLES, 0, 6);

          // Step 4: Draw left dark adaptive stroke (kind 10) at (60, 140, 24, 20) -> center (72, 150)
          gl.useProgram(inkP);
          const ui = (n) => gl.getUniformLocation(inkP, n);
          gl.uniform1i(ui('u_bd'), 0);
          gl.uniform1i(ui('u_ad'), 4);
          gl.uniform1i(ui('u_ad_n'), 1);
          gl.uniform4f(ui('u_ad_box[0]'), 200.0, 150.0, 160.0, 22.0);
          gl.uniform2f(ui('u_vp'), wPt, hPt);
          gl.uniform2f(ui('u_origin'), 0.0, 0.0);
          gl.uniform1f(ui('u_scale'), S3);
          gl.uniform1f(ui('u_top'), H3);
          gl.uniform4f(ui('u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
          gl.uniform4f(ui('u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
          va4(0, 60.0, 140.0, 24.0, 20.0);
          va4(1, 6.0, 10.0, 0.0, 0.0);
          va4(2, 0.14, 0.15, 0.17, 1.0);
          va4(3, 0.1, 0.5, 0.9, 0.5);
          va4(4, 0.0, 0.0, 1e9, 1e9);
          va4(5, 0.0, 200.0, 150.0, 44.0);
          va4(9, 6.0, 6.0, 6.0, 6.0);
          gl.drawArrays(gl.TRIANGLES, 0, 6);

          const out = new Uint8Array(W3 * H3 * 4);
          gl.readPixels(0, 0, W3, H3, gl.RGBA, gl.UNSIGNED_BYTE, out);
          const lumAt = (xPt, yPt) => {
            const fy = H3 - 1 - Math.round(yPt * S3);
            const idx = (fy * W3 + Math.round(xPt * S3)) * 4;
            return (0.2126 * out[idx] + 0.7152 * out[idx + 1] + 0.0722 * out[idx + 2]) / 255.0;
          };
          return { ink: lumAt(72, 150), glassL: lumAt(140, 150), glassR: lumAt(310, 150), adTVal };
        };

        const r0 = runAdCase(184, 103 / 255, true);
        const frostRes = [0.522, 0.752, 0.913].map((a) => ({ a, ...runAdCase(184, a, false) }));
        const rBack = runAdCase(184, 103 / 255, false);
        const r65 = runAdCase(400, 0.752, true);
        const rDark0 = runAdCase(400, 103 / 255, true);
        const r95 = runAdCase(400, 0.913, false);

        const v13Ok = r0.ink < 0.25 && rBack.ink < 0.25 &&
          frostRes.every((r) => r.ink < 0.25 && r.glassL > 0.56) &&
          r65.ink < 0.25 && r65.glassR > 0.72 &&
          rDark0.ink > 0.75 && rDark0.glassR < 0.35 &&
          r95.adTVal <= 0.02 && r95.ink < 0.25 && r95.glassR > 0.85;
        pushVec('V13 light adaptive glass opacity (half-dark uniform + full-dark snap)', v13Ok,
          [Number(r0.ink.toFixed(3)), Number(frostRes[1].ink.toFixed(3)), Number(rBack.ink.toFixed(3)), Number(r65.ink.toFixed(3)), Number(r65.glassR.toFixed(3)), Number(r95.ink.toFixed(3)), Number(r95.glassR.toFixed(3)), Number(r95.adTVal.toFixed(3))],
          'l0<0.25, frost ink<0.25 glass>0.56, lBack<0.25, full65 ink<0.25 glass>0.72, full95 snap t<=0.02 ink<0.25 glass>0.85');

        // V14: adaptive glass over kind 9 native-view holes (AD_FS through bit in u_param.y, FS u_through fallback):
        // a fully transparent hole (a == 0) composites over white before its luma, so Light glass keeps dark ink;
        // an opaque black stage (a == 1) and a 70% black scrim over the hole (premultiplied, Porter-Duff over) still
        // flip to dark glass + white ink; without the through bit the hole reads as black as before.
        const runHoleCase = (rgba, through) => {
          const bgBuf = new Uint8Array(W3 * H3 * 4);
          for (let i = 0; i < W3 * H3 * 4; i += 4) { bgBuf[i] = rgba[0]; bgBuf[i + 1] = rgba[1]; bgBuf[i + 2] = rgba[2]; bgBuf[i + 3] = rgba[3]; }
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, W3, H3, 0, gl.RGBA, gl.UNSIGNED_BYTE, bgBuf);
          const cur = adC, nxt = 1 - cur;
          gl.disable(gl.BLEND);
          gl.bindFramebuffer(gl.FRAMEBUFFER, adF[nxt]);
          gl.viewport(0, 0, 16, 1);
          gl.useProgram(adP);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.uniform1i(gl.getUniformLocation(adP, 'u_bd'), 0);
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, adT[cur]);
          gl.uniform1i(gl.getUniformLocation(adP, 'u_prev'), 1);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_box'), 200.0, 150.0, 160.0, 22.0);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_param'), -103 / 255, 1.0 + (through ? 2.0 : 0.0) + 4.0, 1.0 / 60.0, 0.0);
          gl.drawArrays(gl.TRIANGLES, 0, 3);
          const adPx = new Uint8Array(4);
          gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, adPx);
          const adTVal = (adPx[0] * 256 + adPx[1]) / 65535.0;
          adC = nxt;
          const inkLuma = (adN) => {
            gl.bindFramebuffer(gl.FRAMEBUFFER, null);
            gl.viewport(0, 0, W3, H3);
            gl.disable(gl.BLEND);
            gl.clearColor(0, 0, 0, 0);
            gl.clear(gl.COLOR_BUFFER_BIT);
            gl.useProgram(inkP);
            const ui = (n) => gl.getUniformLocation(inkP, n);
            gl.activeTexture(gl.TEXTURE0);
            gl.bindTexture(gl.TEXTURE_2D, bdTex);
            gl.activeTexture(gl.TEXTURE4);
            gl.bindTexture(gl.TEXTURE_2D, adT[adC]);
            gl.uniform1i(ui('u_bd'), 0);
            gl.uniform1i(ui('u_ad'), 4);
            gl.uniform1i(ui('u_ad_n'), adN);
            gl.uniform1f(ui('u_through'), through ? 1.0 : 0.0);
            gl.uniform4f(ui('u_ad_box[0]'), 200.0, 150.0, 160.0, 22.0);
            gl.uniform2f(ui('u_vp'), wPt, hPt);
            gl.uniform2f(ui('u_origin'), 0.0, 0.0);
            gl.uniform1f(ui('u_scale'), S3);
            gl.uniform1f(ui('u_top'), H3);
            gl.uniform4f(ui('u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
            gl.uniform4f(ui('u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
            va4(0, 60.0, 140.0, 24.0, 20.0);
            va4(1, 6.0, 10.0, 0.0, 0.0);
            va4(2, 24 / 255, 24 / 255, 27 / 255, 1.0);
            va4(3, 0.1, 0.5, 0.9, 0.5);
            va4(4, 0.0, 0.0, 1e9, 1e9);
            va4(5, 0.0, 200.0, 150.0, 44.0);
            va4(9, 6.0, 6.0, 6.0, 6.0);
            gl.drawArrays(gl.TRIANGLES, 0, 6);
            const o = new Uint8Array(4);
            gl.readPixels(Math.round(72 * S3), H3 - 1 - Math.round(150 * S3), 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, o);
            gl.uniform1f(ui('u_through'), 0.0);
            return (0.2126 * o[0] + 0.7152 * o[1] + 0.0722 * o[2]) / 255.0;
          };
          return { adT: adTVal, inkSlot: inkLuma(1), inkFallback: inkLuma(0) };
        };
        const hHole = runHoleCase([0, 0, 0, 0], true);
        const hLegacy = runHoleCase([0, 0, 0, 0], false);
        const hStage = runHoleCase([0, 0, 0, 255], true);
        const hScrim = runHoleCase([0, 0, 0, 179], true);
        const v14Ok = hHole.adT <= 0.05 && hHole.inkSlot < 0.25 && hHole.inkFallback < 0.25 &&
          hLegacy.adT >= 0.95 &&
          hStage.adT >= 0.95 && hStage.inkSlot > 0.75 && hStage.inkFallback < 0.25 &&
          hScrim.adT >= 0.95 && hScrim.inkSlot > 0.75 && hScrim.inkFallback < 0.25;
        const r3 = (v) => Number(v.toFixed(3));
        pushVec('V14 adaptive glass over kind 9 hole (through: dark ink; clear-invert stage & 70% scrim: white ink slotted, dark ink unslotted)', v14Ok,
          [r3(hHole.adT), r3(hHole.inkSlot), r3(hHole.inkFallback), r3(hLegacy.adT), r3(hStage.adT), r3(hStage.inkSlot), r3(hStage.inkFallback), r3(hScrim.adT), r3(hScrim.inkSlot), r3(hScrim.inkFallback)],
          'hole t<=0.05 ink<0.25, no-through hole t>=0.95, stage & scrim70 t>=0.95 inkSlot>0.75 inkFallback<0.25');

        // V15: Same-polarity default light adaptive on black (stays bright & densified, dark ink) + dark more_contrast (is_dark==2, tint_a=0.52) over white
        const rSamePol = runAdCase(400, 103 / 255, true, false);
        const bgWhite = new Uint8Array(W3 * H3 * 4).fill(255);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, bdTex);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, W3, H3, 0, gl.RGBA, gl.UNSIGNED_BYTE, bgWhite);
        {
          const cur = adC, nxt = 1 - cur;
          gl.disable(gl.BLEND);
          gl.bindFramebuffer(gl.FRAMEBUFFER, adF[nxt]);
          gl.viewport(0, 0, 16, 1);
          gl.useProgram(adP);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.uniform1i(gl.getUniformLocation(adP, 'u_bd'), 0);
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, adT[cur]);
          gl.uniform1i(gl.getUniformLocation(adP, 'u_prev'), 1);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_box'), 200.0, 150.0, 160.0, 22.0);
          gl.uniform4f(gl.getUniformLocation(adP, 'u_param'), 2.0 + 0.52, 1.0, 1.0 / 60.0, 0.0);
          gl.drawArrays(gl.TRIANGLES, 0, 3);
          adC = nxt;
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          gl.viewport(0, 0, W3, H3);
          gl.clearColor(1, 1, 1, 1);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.useProgram(prog);
          gl.enable(gl.BLEND);
          gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.activeTexture(gl.TEXTURE4);
          gl.bindTexture(gl.TEXTURE_2D, adT[adC]);
          gl.uniform1i(u('u_bd'), 0);
          gl.uniform1i(u('u_ad'), 4);
          gl.uniform1i(u('u_ad_n'), 1);
          gl.uniform4f(u('u_ad_box[0]'), 200.0, 150.0, 160.0, 22.0);
          va4(0, 40.0, 128.0, 320.0, 44.0);
          va4(1, 22.0, 6.0, 1.0, 2.0);
          va4(2, 32 / 255, 32 / 255, 32 / 255, 0.52);
          va4(3, 0.0, 14.0, -1.0, 1.0);
          va4(4, 0.0, 0.0, 1e9, 1e9);
          va4(5, -1.0, 0.0, 0.0, 0.0);
          va4(9, 22.0, 22.0, 22.0, 22.0);
          gl.drawArrays(gl.TRIANGLES, 0, 6);
        }
        const mcPx = new Uint8Array(4);
        gl.readPixels(Math.round(200 * S3), H3 - 1 - Math.round(150 * S3), 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, mcPx);
        const v15Ok = rSamePol.glassR > 0.62 && rSamePol.ink < 0.25 && mcPx[0] >= 60 && mcPx[0] <= 112;
        pushVec('V15 same-polarity light on black & dark more_contrast (is_dark==2) on white', v15Ok,
          [r3(rSamePol.glassR), r3(rSamePol.ink), mcPx[0]],
          'samePol glass>0.62 ink<0.25, dark_mc r in 60..112');

        // V17: VS_AD dark-glass adaptive ink contrast boost, local bright-patch scan, and u_ad_cur slot disambiguation
        {
          const runDarkInk = (bgFn, slots, curMask) => {
            const bgBuf = new Uint8Array(W3 * H3 * 4);
            for (let y = 0; y < H3; y++) {
              const yPt = (H3 - 1 - y) / S3;
              for (let x = 0; x < W3; x++) {
                const c = bgFn(x / S3, yPt);
                const idx = (y * W3 + x) * 4;
                bgBuf[idx] = c[0]; bgBuf[idx + 1] = c[1]; bgBuf[idx + 2] = c[2]; bgBuf[idx + 3] = 255;
              }
            }
            gl.activeTexture(gl.TEXTURE0);
            gl.bindTexture(gl.TEXTURE_2D, bdTex);
            gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, W3, H3, 0, gl.RGBA, gl.UNSIGNED_BYTE, bgBuf);
            const cur = adC, nxt = 1 - cur;
            gl.disable(gl.BLEND);
            gl.bindFramebuffer(gl.FRAMEBUFFER, adF[nxt]);
            gl.viewport(0, 0, 16, 1);
            gl.enable(gl.SCISSOR_TEST);
            gl.useProgram(adP);
            gl.activeTexture(gl.TEXTURE0);
            gl.bindTexture(gl.TEXTURE_2D, bdTex);
            gl.uniform1i(gl.getUniformLocation(adP, 'u_bd'), 0);
            gl.activeTexture(gl.TEXTURE1);
            gl.bindTexture(gl.TEXTURE_2D, adT[cur]);
            gl.uniform1i(gl.getUniformLocation(adP, 'u_prev'), 1);
            gl.uniform4f(gl.getUniformLocation(adP, 'u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
            gl.uniform4f(gl.getUniformLocation(adP, 'u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
            for (let si = 0; si < slots.length; si++) {
              const s = slots[si];
              gl.scissor(si, 0, 1, 1);
              gl.uniform4f(gl.getUniformLocation(adP, 'u_box'), s.cx, s.cy, s.hx, s.hy);
              gl.uniform4f(gl.getUniformLocation(adP, 'u_param'), s.p0, 1.0, 1.0 / 60.0, si);
              gl.drawArrays(gl.TRIANGLES, 0, 3);
            }
            gl.disable(gl.SCISSOR_TEST);
            adC = nxt;
            gl.bindFramebuffer(gl.FRAMEBUFFER, null);
            gl.viewport(0, 0, W3, H3);
            gl.clearColor(0, 0, 0, 1);
            gl.clear(gl.COLOR_BUFFER_BIT);
            gl.useProgram(inkP);
            const ui = (n) => gl.getUniformLocation(inkP, n);
            gl.activeTexture(gl.TEXTURE0);
            gl.bindTexture(gl.TEXTURE_2D, bdTex);
            gl.activeTexture(gl.TEXTURE4);
            gl.bindTexture(gl.TEXTURE_2D, adT[adC]);
            gl.uniform1i(ui('u_bd'), 0);
            gl.uniform1i(ui('u_ad'), 4);
            gl.uniform1i(ui('u_ad_n'), slots.length);
            gl.uniform1i(ui('u_ad_cur'), curMask);
            for (let si = 0; si < slots.length; si++) {
              const s = slots[si];
              gl.uniform4f(ui('u_ad_box[' + si + ']'), s.cx, s.cy, s.hx, s.hy);
            }
            gl.uniform2f(ui('u_vp'), wPt, hPt);
            gl.uniform2f(ui('u_origin'), 0.0, 0.0);
            gl.uniform1f(ui('u_scale'), S3);
            gl.uniform1f(ui('u_top'), H3);
            gl.uniform4f(ui('u_map'), 1.0 / wPt, 1.0 / hPt, 0.0, 0.0);
            gl.uniform4f(ui('u_uvc'), 0.5 / W3, 0.5 / H3, 1.0 - 0.5 / W3, 1.0 - 0.5 / H3);
            va4(0, 192.0, 142.0, 16.0, 16.0);
            va4(1, 6.0, 10.0, 0.0, 0.0);
            va4(2, 0.68, 0.68, 0.68, 1.0);
            va4(3, 0.1, 0.5, 0.9, 0.5);
            va4(4, 0.0, 0.0, 1e9, 1e9);
            va4(5, 0.0, 200.0, 150.0, 40.0);
            va4(9, 6.0, 6.0, 6.0, 6.0);
            gl.drawArrays(gl.TRIANGLES, 0, 6);
            const o = new Uint8Array(4);
            gl.readPixels(Math.round(200 * S3), H3 - 1 - Math.round(150 * S3), 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, o);
            return o[0];
          };
          const dkSlot = { cx: 200.0, cy: 150.0, hx: 70.0, hy: 20.0, p0: 1.0 + 0.32 };
          const ltSlot = { cx: 200.0, cy: 150.0, hx: 70.0, hy: 20.0, p0: -0.404 };
          const ltInner = { cx: 200.0, cy: 150.0, hx: 30.0, hy: 20.0, p0: -0.404 };
          const brightDk = runDarkInk(() => [255, 255, 255], [dkSlot], 1);
          const darkDk = runDarkInk(() => [3, 3, 3], [dkSlot], 1);
          const brightLt = runDarkInk(() => [255, 255, 255], [ltSlot], 1);
          const patchDk = runDarkInk(
            (x, y) => (x >= 195 && x <= 205 && y >= 145 && y <= 155) ? [255, 255, 255] : [3, 3, 3],
            [dkSlot], 1,
          );
          const overlapLt = runDarkInk(() => [255, 255, 255], [dkSlot, ltInner], 2);
          const v17Ok = brightDk >= 235 &&
            darkDk >= 150 && darkDk <= 195 && darkDk < brightDk - 40 &&
            brightLt >= 150 && brightLt <= 195 &&
            patchDk >= 235 &&
            overlapLt >= 150 && overlapLt <= 195;
          pushVec('V17 VS_AD dark-glass adaptive ink (bright/dark/light/local-patch/u_ad_cur overlap)', v17Ok,
            [brightDk, darkDk, brightLt, patchDk, overlapLt],
            'brightDk>=235, darkDk in 150..195, brightLt in 150..195, patchDk>=235, overlapLt in 150..195');
        }

        gl.useProgram(prog);
        gl.uniform1i(u('u_ad_n'), 0);
        for (let i = 0; i < 2; i++) { gl.deleteFramebuffer(adF[i]); gl.deleteTexture(adT[i]); }

        // V16: Progressive .soft scroll-edge glass (kind 5, a_pad.z = -1.0) attenuation along its easeInEaseOut^0.92 mask
        {
          const frostItem = programs.find((p) => p.name === 'FS(ONE_KIND=5)');
          const frostP = mkProg(frostItem);
          const uf = (n) => gl.getUniformLocation(frostP, n);
          const Wf = 320, Hf = 240, Sf = 2.0;
          canvas.width = Wf;
          canvas.height = Hf;
          gl.viewport(0, 0, Wf, Hf);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, bdTex);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([0, 0, 0, 255]));
          gl.clearColor(0, 0, 0, 1);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.useProgram(frostP);
          gl.enable(gl.BLEND);
          gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          gl.uniform1i(uf('u_bd'), 0);
          gl.uniform2f(uf('u_vp'), 160.0, 120.0);
          gl.uniform2f(uf('u_origin'), 0.0, 0.0);
          gl.uniform1f(uf('u_scale'), Sf);
          gl.uniform1f(uf('u_top'), Hf);
          gl.uniform4f(uf('u_map'), 1.0 / 160.0, 1.0 / 120.0, 0.0, 0.0);
          gl.uniform4f(uf('u_uvc'), 0.0, 0.0, 1.0, 1.0);
          va4(0, 0.0, 0.0, 160.0, 80.0);
          va4(1, 0.0, 5.0, 1.0, 8.0);
          va4(2, 1.0, 1.0, 1.0, 0.8);
          va4(3, 0.0, 0.0, 0.0, 1.0);
          va4(4, 0.0, 0.0, 1e9, 1e9);
          va4(5, -1.0, 0.0, -1.0, 0.0);
          va4(6, 0.0, 0.0, 0.0, 0.0);
          va4(7, 0.0, 0.0, 0.0, 0.0);
          va4(8, 0.0, 0.0, 0.0, 0.0);
          va4(9, 0.0, 0.0, 0.0, 0.0);
          va4(10, 0.0, 0.0, 1e9, 1e9);
          va4(11, 0.0, 0.0, 0.0, 0.0);
          va4(12, 0.0, 0.0, 0.0, 0.0);
          va4(13, 0.0, 0.0, 80.0, 80.0);
          va4(14, 0.0, 0.0, 0.0, 0.0);
          gl.drawArrays(gl.TRIANGLES, 0, 6);
          const outF = new Uint8Array(Wf * Hf * 4);
          gl.readPixels(0, 0, Wf, Hf, gl.RGBA, gl.UNSIGNED_BYTE, outF);
          const chAt = (px, py) => outF[((Hf - 1 - py) * Wf + px) * 4];
          const rTop = chAt(160, 4);
          const rQ3 = chAt(160, 40);
          const rMid = chAt(160, 80);
          const rQ1 = chAt(160, 120);
          const rEdge = chAt(160, 158);
          const rOut = chAt(160, 190);
          // Progressive glass owns its easing. A smooth fade must not ease the input a second time.
          gl.clear(gl.COLOR_BUFFER_BIT);
          va4(13, 0.0, 0.0, 80.0, -80.0);
          gl.drawArrays(gl.TRIANGLES, 0, 6);
          const smoothF = new Uint8Array(outF.length);
          gl.readPixels(0, 0, Wf, Hf, gl.RGBA, gl.UNSIGNED_BYTE, smoothF);
          let diffPixels = 0;
          for (let i = 0; i < outF.length; i += 4) {
            if (outF[i] !== smoothF[i] || outF[i + 1] !== smoothF[i + 1] ||
                outF[i + 2] !== smoothF[i + 2] || outF[i + 3] !== smoothF[i + 3]) diffPixels++;
          }
          // 0.8 * 255 * easeInEaseOut(fade_r)^0.92: fade_r 0.75 -> ~179, 0.5 -> ~107, 0.25 -> ~31
          const v16Ok = rTop >= 195 && rTop <= 212 && rQ3 >= 172 && rQ3 <= 186 && rMid >= 100 && rMid <= 114 &&
            rQ1 >= 25 && rQ1 <= 38 && rEdge <= 5 && rOut === 0 && diffPixels === 0;
          pushVec('V16 progressive .soft scroll-edge easeInEaseOut^0.92 attenuation and smooth fade parity', v16Ok,
            [rTop, rQ3, rMid, rQ1, rEdge, rOut, diffPixels],
            'top [195..212], fade_r~=0.75 [172..186], 0.5 [100..114], 0.25 [25..38], edge<=5, out==0, diffPixels==0');
          va4(13, 0.0, 0.0, 0.0, 0.0);
        }

      }

      gl.deleteTexture(bdTex);
      gl.deleteProgram(bgProg);
      gl.deleteShader(bgVs);
      gl.deleteShader(bgFs);
    }

    if (drawsMain && passed === programs.length) {
      // V18: Surface layers on WebGL2 via FS(ONE_KIND=-1) (VS_AD):
      // (1) kind == 16 linear gradient endpoints, midpoint, rounded corner clip, and fractional-edge grow=1.0 AA fringe;
      // (2) kind == 2 inset shadow (v_c2.x = -1.0) sharp top highlight (zero side leak) and soft inset shadow (zero outer leak).
      {
        const monoItem = programs.find((p) => p.name === 'FS(ONE_KIND=-1)');
        const monoP = mkProg(monoItem);
        const um = (n) => gl.getUniformLocation(monoP, n);
        const Ws = 320, Hs = 240, Ss = 2.0;
        canvas.width = Ws;
        canvas.height = Hs;
        gl.viewport(0, 0, Ws, Hs);
        gl.useProgram(monoP);
        gl.enable(gl.BLEND);
        gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        gl.uniform2f(um('u_vp'), 160.0, 120.0);
        gl.uniform2f(um('u_origin'), 0.0, 0.0);
        gl.uniform1f(um('u_scale'), Ss);
        gl.uniform1f(um('u_top'), Hs);
        gl.uniform1i(um('u_ad_n'), 0);
        if (um('u_img')) gl.uniform1i(um('u_img'), 1);
        if (um('u_bd')) gl.uniform1i(um('u_bd'), 2);
        if (um('u_ad')) gl.uniform1i(um('u_ad'), 4);
        if (um('u_veil')) gl.uniform1i(um('u_veil'), 5);
        if (um('u_atlas')) gl.uniform1i(um('u_atlas'), 6);
        const resetAttrs = () => {
          va4(4, 0.0, 0.0, 1e9, 1e9);
          va4(5, 0.0, 0.0, 0.0, 0.0);
          va4(6, 0.0, 0.0, 0.0, 0.0);
          va4(7, 0.0, 0.0, 0.0, 0.0);
          va4(8, 0.0, 0.0, 0.0, 0.0);
          va4(9, 0.0, 0.0, 0.0, 0.0);
          va4(10, 0.0, 0.0, 1e9, 1e9);
          va4(11, 0.0, 0.0, 0.0, 0.0);
          va4(12, 0.0, 0.0, 0.0, 0.0);
          va4(13, 0.0, 0.0, 0.0, 0.0);
          va4(14, 0.0, 0.0, 0.0, 0.0);
        };
        const readPx = () => {
          const buf = new Uint8Array(Ws * Hs * 4);
          gl.readPixels(0, 0, Ws, Hs, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          return (px, py) => {
            const i = ((Hs - 1 - py) * Ws + px) * 4;
            return [buf[i], buf[i + 1], buf[i + 2], buf[i + 3]];
          };
        };

        // 1a. kind == 16 vertical red->blue gradient at y=20.30 (40.6px): row py=40 (center 40.5px, 0.1px outside top)
        // requires VS_AD grow=1.0 to rasterize the anti-aliased fringe.
        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(0, 20.0, 20.30, 80.0, 40.0);
        va4(1, 0.0, 16.0, 0.0, 0.0);
        va4(2, 1.0, 0.0, 0.0, 1.0);
        va4(3, 0.0, 0.0, 1.0, 1.0);
        va4(5, 0.0, 0.0, 1.0, 0.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        const atGrad = readPx();
        const gFringe = atGrad(120, 40)[0];
        const gTop = atGrad(120, 44);
        const gMid = atGrad(120, 81);
        const gBot = atGrad(120, 118);

        // 1b. kind == 16 rounded rect (r=12): outer corner stays black, interior is shaded
        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(0, 20.0, 20.0, 80.0, 40.0);
        va4(1, 12.0, 16.0, 0.0, 0.0);
        va4(2, 1.0, 0.0, 0.0, 1.0);
        va4(3, 0.0, 0.0, 1.0, 1.0);
        va4(5, 0.0, 0.0, 1.0, 0.0);
        va4(9, 12.0, 12.0, 12.0, 12.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        const atRnd = readPx();
        const gCornerOut = atRnd(42, 42)[0];
        const gCornerIn = atRnd(120, 80);

        // 2a. kind == 2 sharp inset top highlight (c2=(-1, 0, 1.0, 0), blur=0): top edge lit, side & center 0
        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(0, 20.0, 20.0, 80.0, 40.0);
        va4(1, 8.0, 2.0, 0.0, 0.0);
        va4(2, 1.0, 1.0, 1.0, 1.0);
        va4(3, -1.0, 0.0, 1.0, 0.0);
        va4(9, 8.0, 8.0, 8.0, 8.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        const atSharp = readPx();
        const inSharpTop = atSharp(120, 40)[0];
        const inSharpSide = atSharp(40, 80)[0];
        const inSharpMid = atSharp(120, 80)[0];

        // 2b. kind == 2 soft inset shadow (c2=(-1, 0, 4.0, 0), sigma=2.0): inside top shaded, outside 0
        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(0, 20.0, 20.0, 80.0, 40.0);
        va4(1, 8.0, 2.0, 0.0, 2.0);
        va4(2, 1.0, 1.0, 1.0, 1.0);
        va4(3, -1.0, 0.0, 4.0, 0.0);
        va4(9, 8.0, 8.0, 8.0, 8.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        const atSoft = readPx();
        const inSoftTop = atSoft(120, 44)[0];
        const inSoftOut = atSoft(120, 36)[0];

        // 2c. Specialized single-kind FS(ONE_KIND=2) (VS): must match FS(ONE_KIND=-1) for sharp & soft inset shadow
        const k2Item = programs.find((p) => p.name === 'FS(ONE_KIND=2)');
        const k2P = mkProg(k2Item);
        const uk2 = (n) => gl.getUniformLocation(k2P, n);
        gl.useProgram(k2P);
        gl.uniform2f(uk2('u_vp'), 160.0, 120.0);
        gl.uniform2f(uk2('u_origin'), 0.0, 0.0);
        gl.uniform1f(uk2('u_scale'), Ss);
        gl.uniform1f(uk2('u_top'), Hs);
        if (uk2('u_img')) gl.uniform1i(uk2('u_img'), 1);
        if (uk2('u_bd')) gl.uniform1i(uk2('u_bd'), 2);
        if (uk2('u_ad')) gl.uniform1i(uk2('u_ad'), 4);
        if (uk2('u_veil')) gl.uniform1i(uk2('u_veil'), 5);
        if (uk2('u_atlas')) gl.uniform1i(uk2('u_atlas'), 6);

        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(0, 20.0, 20.0, 80.0, 40.0);
        va4(1, 8.0, 2.0, 0.0, 0.0);
        va4(2, 1.0, 1.0, 1.0, 1.0);
        va4(3, -1.0, 0.0, 1.0, 0.0);
        va4(9, 8.0, 8.0, 8.0, 8.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        const atSharp2 = readPx();
        const in2SharpTop = atSharp2(120, 40)[0];
        const in2SharpSide = atSharp2(40, 80)[0];
        const in2SharpMid = atSharp2(120, 80)[0];

        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(0, 20.0, 20.0, 80.0, 40.0);
        va4(1, 8.0, 2.0, 0.0, 2.0);
        va4(2, 1.0, 1.0, 1.0, 1.0);
        va4(3, -1.0, 0.0, 4.0, 0.0);
        va4(9, 8.0, 8.0, 8.0, 8.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        const atSoft2 = readPx();
        const in2SoftTop = atSoft2(120, 44)[0];
        const in2SoftOut = atSoft2(120, 36)[0];

        const v18Ok =
          gFringe >= 85 && gFringe <= 125 &&
          gTop[0] >= 230 && gTop[2] <= 25 &&
          gMid[0] >= 115 && gMid[0] <= 140 && gMid[2] >= 115 && gMid[2] <= 140 &&
          gBot[2] >= 230 && gBot[0] <= 25 &&
          gCornerOut === 0 &&
          gCornerIn[0] >= 115 && gCornerIn[0] <= 140 && gCornerIn[2] >= 115 && gCornerIn[2] <= 140 &&
          inSharpTop >= 230 && inSharpSide <= 2 && inSharpMid === 0 &&
          inSoftTop >= 100 && inSoftOut === 0 &&
          in2SharpTop === inSharpTop && in2SharpSide === inSharpSide && in2SharpMid === inSharpMid &&
          in2SoftTop === inSoftTop && in2SoftOut === inSoftOut;
        pushVec('V18 surface layers (kind 16 gradient + VS_AD grow AA fringe, kind 2 sharp & soft inset via FS(-1) & FS(2))', v18Ok,
          [gFringe, gTop[0], gMid[0], gMid[2], gBot[2], gCornerOut, gCornerIn[0], gCornerIn[2], inSharpTop, inSharpSide, inSharpMid, inSoftTop, inSoftOut, in2SharpTop, in2SharpSide, in2SharpMid, in2SoftTop, in2SoftOut],
          'fringe [85..125], topR>=230, midRB [115..140], botB>=230, cornerOut==0, cornerInRB [115..140], sharpTop>=230/side<=2/mid==0, softTop>=100/out==0, FS(2)==FS(-1)');

        // V19: Shader-level WebGL2 FBO offscreen layer sampling with flipped-UV (v0=1, dv=-1) + circular clip_out (orc < 0).
        const layerTex = gl.createTexture();
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, layerTex);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, Ws, Hs, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        gl.bindTexture(gl.TEXTURE_2D, null); // avoid WebGL2 render-to-texture feedback loop on TEXTURE1
        const layerFbo = gl.createFramebuffer();
        gl.bindFramebuffer(gl.FRAMEBUFFER, layerFbo);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, layerTex, 0);
        gl.useProgram(monoP);
        gl.viewport(0, 0, Ws, Hs);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        // Render previous frame into offscreen layer FBO: red ground + top-left white + bottom-right green.
        resetAttrs();
        va4(0, -16.0, -16.0, 192.0, 152.0);
        va4(1, 0.0, 0.0, 0.0, 0.0);
        va4(2, 0.92, 0.14, 0.14, 1.0);
        va4(3, 0.0, 0.0, 0.0, 0.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        va4(0, 8.0, 8.0, 40.0, 40.0);
        va4(2, 1.0, 1.0, 1.0, 1.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        va4(0, 112.0, 72.0, 40.0, 40.0);
        va4(2, 0.12, 0.88, 0.24, 1.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);

        // Composite back onto default framebuffer: blue new frame + kind==4 layer with flip_layer_uvs + circular clip_out.
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        gl.viewport(0, 0, Ws, Hs);
        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(0, 0.0, 0.0, 160.0, 120.0);
        va4(1, 0.0, 0.0, 0.0, 0.0);
        va4(2, 0.08, 0.32, 0.94, 1.0);
        va4(3, 0.0, 0.0, 0.0, 0.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);

        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, layerTex);
        resetAttrs();
        va4(0, 0.0, 0.0, 160.0, 120.0);
        va4(1, 0.0, 4.0, 0.0, 0.0);
        va4(2, 1.0, 1.0, 1.0, 1.0);
        va4(3, 0.0, 1.0, 1.0, -1.0); // web/host.js flip_layer_uvs(0, 0, 1, 1) -> (0, 1, 1, -1)
        va4(10, 50.0, 30.0, 110.0, 90.0);
        va4(11, -30.0, -30.0, -30.0, -30.0);
        gl.drawArrays(gl.TRIANGLES, 0, 6);

        const atSnap = readPx();
        const sCenter = atSnap(160, 120);
        const sTl = atSnap(56, 56);
        const sBr = atSnap(264, 184);
        const sBl = atSnap(40, 184);
        const v19Ok =
          sCenter[2] > 210 && sCenter[0] < 45 &&
          sTl[0] > 235 && sTl[1] > 235 && sTl[2] > 235 &&
          sBr[1] > 200 && sBr[0] < 60 && sBr[2] < 90 &&
          sBl[0] > 200 && sBl[2] < 60;
        pushVec('V19 frame snapshot FBO layer (flip_layer_uvs upright orientation + circular clip_out cutout)', v19Ok,
          [sCenter[0], sCenter[2], sTl[0], sTl[1], sTl[2], sBr[0], sBr[1], sBr[2], sBl[0], sBl[2]],
          'center blue (B>210,R<45), TL white (>235), BR green (G>200,R<60,B<90), BL red (R>200,B<60)');

        // V20: Wave 3c kind == 17 hardware perspective-correct textured quad (v_ramp reuse,
        // flipped-UV FBO 2x2 checkerboard, w=(0.75, 1.25, 0.75, 1.25) -> x=82pt stays RED/BLUE vs affine x=80pt).
        const pqTex = gl.createTexture();
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, pqTex);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, 160, 120, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        gl.bindTexture(gl.TEXTURE_2D, null);
        const pqFbo = gl.createFramebuffer();
        gl.bindFramebuffer(gl.FRAMEBUFFER, pqFbo);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, pqTex, 0);
        gl.useProgram(monoP);
        gl.viewport(0, 0, 160, 120);
        gl.uniform2f(um('u_vp'), 80.0, 60.0);
        gl.uniform1f(um('u_top'), 120.0);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        resetAttrs();
        va4(1, 0.0, 0.0, 0.0, 0.0);
        va4(3, 0.0, 0.0, 0.0, 0.0);
        va4(0, 0.0, 0.0, 40.0, 30.0); va4(2, 1.0, 0.0, 0.0, 1.0); gl.drawArrays(gl.TRIANGLES, 0, 6);
        va4(0, 40.0, 0.0, 40.0, 30.0); va4(2, 0.0, 1.0, 0.0, 1.0); gl.drawArrays(gl.TRIANGLES, 0, 6);
        va4(0, 0.0, 30.0, 40.0, 30.0); va4(2, 0.0, 0.0, 1.0, 1.0); gl.drawArrays(gl.TRIANGLES, 0, 6);
        va4(0, 40.0, 30.0, 40.0, 30.0); va4(2, 1.0, 1.0, 0.0, 1.0); gl.drawArrays(gl.TRIANGLES, 0, 6);

        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        gl.viewport(0, 0, Ws, Hs);
        gl.uniform2f(um('u_vp'), 160.0, 120.0);
        gl.uniform1f(um('u_top'), Hs);
        gl.clearColor(0, 0, 0, 1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, pqTex);
        resetAttrs();
        va4(0, 40.0, 10.0, 80.0, 100.0);
        va4(1, 12.0, 17.0, 80.0, 60.0);
        va4(2, 1.0, 1.0, 1.0, 1.0);
        va4(3, 0.0, 1.0, 1.0, -1.0); // flipped-UV matching web/host.js flipLayerUVs
        va4(8, 40.0, 10.0, 120.0, 30.0);
        va4(9, 40.0, 110.0, 120.0, 90.0);
        va4(13, 0.75, 1.25, 0.75, 1.25);
        gl.drawArrays(gl.TRIANGLES, 0, 6);

        const atPq = readPx();
        const pqTl82 = atPq(164, 90);
        const pqBl82 = atPq(164, 150);
        const pqTr98 = atPq(196, 90);
        const pqBr98 = atPq(196, 150);
        const pqCorner = atPq(82, 24);
        const pqForeL = atPq(90, 44);
        const pqForeR = atPq(230, 44);
        const v20Ok =
          pqTl82[0] > 220 && pqTl82[1] < 30 && pqTl82[2] < 30 &&
          pqBl82[2] > 220 && pqBl82[0] < 30 && pqBl82[1] < 30 &&
          pqTr98[1] > 220 && pqTr98[0] < 30 && pqTr98[2] < 30 &&
          pqBr98[0] > 220 && pqBr98[1] > 220 && pqBr98[2] < 30 &&
          pqCorner[0] === 0 && pqCorner[1] === 0 && pqCorner[2] === 0 &&
          pqForeL[0] > 220 && pqForeR[0] === 0 && pqForeR[1] === 0 && pqForeR[2] === 0;
        pushVec('V20 kind 17 3D perspective quad (true projective midpoint x=82pt, flipped-UV upright, r=12 corner AA)', v20Ok,
          [pqTl82[0], pqBl82[2], pqTr98[1], pqBr98[0], pqCorner[0], pqForeL[0], pqForeR[0]],
          'tl82R>220, bl82B>220, tr98G>220, br98R>220, corner==0, foreL>220/foreR==0');

        // Custom fragment shader + RGBA16F ping-pong + u_flip top-left UV + kind==4 display
        const csInitSpec = programs.find((p) => p.name === 'CUSTOM_SHADER_INIT');
        const csStepSpec = programs.find((p) => p.name === 'CUSTOM_SHADER_STEP');
        let csOk = false;
        let csGot = [];
        if (csInitSpec && csStepSpec) {
          const pInit = mkProg(csInitSpec);
          const pStep = mkProg(csStepSpec);
          const f16Ext = !!gl.getExtension('EXT_color_buffer_float');
          const makeTarget = (wantF16) => {
            const t = gl.createTexture();
            gl.bindTexture(gl.TEXTURE_2D, t);
            gl.texStorage2D(gl.TEXTURE_2D, 1, wantF16 ? gl.RGBA16F : gl.RGBA8, 160, 120);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
            const fb = gl.createFramebuffer();
            gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
            gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
            const complete = gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE;
            return { t, fb, complete };
          };
          let tA = makeTarget(f16Ext);
          let isF16 = f16Ext && tA.complete;
          if (!tA.complete) {
            gl.deleteFramebuffer(tA.fb); gl.deleteTexture(tA.t);
            tA = makeTarget(false);
            isF16 = false;
          }
          const tB = makeTarget(false);
          const cVao = gl.createVertexArray();
          // Pass 1: init into tA (RGBA16F)
          gl.bindFramebuffer(gl.FRAMEBUFFER, tA.fb);
          gl.viewport(0, 0, 160, 120);
          gl.disable(gl.BLEND);
          gl.useProgram(pInit);
          gl.uniform2f(gl.getUniformLocation(pInit, 'invar_res'), 160, 120);
          gl.bindVertexArray(cVao);
          gl.drawArrays(gl.TRIANGLES, 0, 3);
          // Pass 2: step reading tA (u_flip.x = 1.0) + u_data[0].x = 0.25 into tB (RGBA8)
          gl.bindFramebuffer(gl.FRAMEBUFFER, tB.fb);
          gl.viewport(0, 0, 160, 120);
          gl.useProgram(pStep);
          gl.uniform2f(gl.getUniformLocation(pStep, 'invar_res'), 160, 120);
          const uData = new Float32Array(64); uData[0] = 0.25;
          gl.uniform4fv(gl.getUniformLocation(pStep, 'u_data'), uData);
          gl.uniform4fv(gl.getUniformLocation(pStep, 'u_flip'), new Float32Array([1.0, 0.0, 0.0, 0.0]));
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, tA.t);
          gl.uniform1i(gl.getUniformLocation(pStep, 'u_tex0'), 0);
          gl.drawArrays(gl.TRIANGLES, 0, 3);
          // Composite tB via kind == 4 with flipped UVs onto screen (160x120 at 2x)
          gl.bindVertexArray(null);
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          gl.viewport(0, 0, Ws, Hs);
          gl.clearColor(0, 0, 0, 1);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.enable(gl.BLEND);
          gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          gl.useProgram(monoP);
          gl.uniform2f(um('u_vp'), 150.0, 100.0);
          gl.uniform1f(um('u_scale'), 2.0);
          gl.uniform1f(um('u_top'), Hs);
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, tB.t);
          gl.uniform1i(um('u_img'), 1);
          gl.uniform1i(um('u_img_mips'), 1);
          resetAttrs();
          va4(0, 0.0, 0.0, 80.0, 60.0);
          va4(1, 0.0, 4.0, 0.0, 0.0);
          va4(2, 1.0, 1.0, 1.0, 1.0);
          va4(3, 0.0, 1.0, 1.0, -1.0);
          gl.drawArrays(gl.TRIANGLES, 0, 6);
          const atCs = readPx();
          const cTl = atCs(16, 12);
          const cTr = atCs(144, 12);
          const cBl = atCs(16, 108);
          const rLo = isF16 ? 120 : 245, rHi = isF16 ? 136 : 255;
          csOk =
            cTl[0] >= rLo && cTl[0] <= rHi && cTl[1] >= 120 && cTl[1] <= 136 && cTl[2] <= 40 &&
            cTr[0] >= rLo && cTr[0] <= rHi && cTr[1] >= 120 && cTr[1] <= 136 && cTr[2] >= 215 &&
            cBl[0] >= rLo && cBl[0] <= rHi && cBl[1] >= 215 && cBl[2] <= 40;
          csGot = [isF16 ? 1 : 0, cTl[0], cTl[1], cTl[2], cTr[2], cBl[1]];
          gl.deleteVertexArray(cVao);
          gl.deleteFramebuffer(tA.fb); gl.deleteTexture(tA.t);
          gl.deleteFramebuffer(tB.fb); gl.deleteTexture(tB.t);
        }
        pushVec('V21 custom fragment shader + RGBA16F ping-pong + u_flip top-left UV parity', csOk, csGot,
          'f16=1, tl=(128,128,<40), trB>=215, blG>=215');

        // V22: 2-pass border_over / edge_after Porter-Duff inverse compensation parity vs single-pass
        // (opaque, semi-transparent bg + opaque/translucent border, rounded parent clip cover<1, plus leaf transparent AA)
        let maxDiff1x = 0, maxDiff2x = 0, leafMid1x = 0;
        const bCards = [
          [242 / 255, 1.0, 242 / 255, 1.0, false],
          [242 / 255, 1.0, 40 / 255, 1.0, false],
          [242 / 255, 0.5, 40 / 255, 1.0, false],
          [242 / 255, 0.3, 123 / 255, 0.51, false],
          [242 / 255, 0.5, 40 / 255, 1.0, true],
        ];
        for (const sc of [1.0, 2.0]) {
          const rw = Math.round(160 * sc), rh = Math.round(120 * sc);
          canvas.width = rw;
          canvas.height = rh;
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          gl.viewport(0, 0, rw, rh);
          gl.useProgram(monoP);
          gl.uniform2f(um('u_vp'), 160.0, 120.0);
          gl.uniform1f(um('u_scale'), sc);
          gl.uniform1f(um('u_top'), rh);
          gl.clearColor(25 / 255, 25 / 255, 25 / 255, 1.0);
          gl.clear(gl.COLOR_BUFFER_BIT);
          gl.enable(gl.BLEND);
          gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
          const drawBox = (x, y, w, h, r, bg, aBg, bc, aBc, rclip) => {
            resetAttrs();
            va4(0, x, y, w, h);
            va4(1, r, 0.0, 1.0, 0.0);
            va4(2, bg, bg, bg, aBg);
            va4(3, bc, bc, bc, aBc);
            va4(9, r, r, r, r);
            if (rclip) {
              va4(4, x + 0.5, y + 0.5, x + w - 0.5, y + h - 0.5);
              va4(6, r + 1.0, r + 1.0, r + 1.0, r + 1.0);
            }
            gl.drawArrays(gl.TRIANGLES, 0, 6);
          };
          for (let i = 0; i < bCards.length; i++) {
            const x = 4.0 + i * 30.0;
            const [bg, bga, oc, oca, rc] = bCards[i];
            drawBox(x, 6.0, 26.0, 28.0, 7.0, bg, bga, 0.0, -oca, rc);
            drawBox(x, 6.0, 26.0, 28.0, 7.0, 0.0, 0.0, oc, oca, rc);
            drawBox(x, 42.0, 26.0, 28.0, 7.0, bg, bga, oc, oca, rc);
          }
          // Leaf transparent border (bw=1, c2.a=0, no Pass 2)
          drawBox(10.5, 80.0, 30.0, 30.0, 8.0, 242 / 255, 1.0, 0.0, 0.0, false);
          const buf = new Uint8Array(rw * rh * 4);
          gl.readPixels(0, 0, rw, rh, gl.RGBA, gl.UNSIGNED_BYTE, buf);
          let md = 0;
          const yTop = Math.round(4 * sc), yBot = Math.round(40 * sc), bh = Math.round(32 * sc);
          for (let dy = 0; dy < bh; dy++) {
            const rTop = rh - 1 - (yTop + dy);
            const rBot = rh - 1 - (yBot + dy);
            for (let x = 0; x < rw; x++) {
              const d = Math.abs(buf[(rTop * rw + x) * 4] - buf[(rBot * rw + x) * 4]);
              if (d > md) md = d;
            }
          }
          if (sc === 1.0) {
            maxDiff1x = md;
            leafMid1x = buf[((rh - 1 - 95) * rw + 11) * 4];
          } else {
            maxDiff2x = md;
          }
        }
        canvas.width = Ws;
        canvas.height = Hs;
        pushVec('V22 2-pass border_over Porter-Duff inverse compensation parity (opaque, semi-bg, rclip, leaf AA)',
          maxDiff1x <= 1 && maxDiff2x <= 1 && leafMid1x >= 120 && leafMid1x <= 148,
          [maxDiff1x, maxDiff2x, leafMid1x],
          'maxDiff1x<=1, maxDiff2x<=1, leafMid1x in [120,148]');
        gl.deleteFramebuffer(pqFbo);
        gl.deleteTexture(pqTex);
        gl.deleteFramebuffer(layerFbo);
        gl.deleteTexture(layerTex);
      }
    }
    for (const p of compiledProgs.values()) {
      gl.deleteProgram(p);
    }
    compiledProgs.clear();

    if (compactOnly) {
      if (!glTracker.isLost()) {
        const compactOk = passed === programs.length &&
          attribChecks.length === passed &&
          attribPassed === attribChecks.length &&
          pixels.every(p => (!p.errors || !p.errors.length) && Array.isArray(p.data) && p.data.some(v => v !== 0));
        if (!compactOk) {
          const probe = probeGpuReadbackAlive(gl, rawReadPixels);
          if (!probe.alive) {
            glTracker.markLost('silent-gpu-dead:compact:rgba=' + probe.rgba.join(',') + ':err=' + probe.glError);
          }
        }
      }
      if (glTracker.isLost()) {
        await post(glTracker.report({ pixels, results, attribChecks, passed, attribPassed }));
        return;
      }
      await post({ pixels, results, attribChecks, passed, attribPassed });
      return;
    }
    const other = await compactResult;
    pending.forEach((compare, i) => compare(other && other.pixels[i]));
    if (part === 'liquid') {
      const own = item => item.name !== 'FS(ONE_KIND=10)' && item.name !== 'attrib budget: FS(ONE_KIND=10)';
      const owned = { results: results.filter(own), attribChecks: attribChecks.filter(own) };
      const ownedPassed = owned.results.filter(r => r.ok).length;
      const ownedAttribPassed = owned.attribChecks.filter(c => c.ok).length;
      if (!glTracker.isLost()) {
        const liquidOk = passed === programs.length &&
          ownedPassed === owned.results.length &&
          ownedAttribPassed === owned.attribChecks.length &&
          drawPassed === drawChecks.length &&
          vectorsPassed === vectorResults.length;
        if (!liquidOk) {
          const probe = probeGpuReadbackAlive(gl, rawReadPixels);
          if (!probe.alive) {
            glTracker.markLost('silent-gpu-dead:liquid:rgba=' + probe.rgba.join(',') + ':err=' + probe.glError);
          }
        }
      }
      if (glTracker.isLost()) {
        await post(glTracker.report({ ...owned, passed: ownedPassed, attribPassed: ownedAttribPassed,
          drawn: false, drawChecks, drawPassed, vectors: vectorResults, vectorsPassed }));
        return;
      }
      await post({ ...owned, passed: ownedPassed, attribPassed: ownedAttribPassed,
        drawn: passed === programs.length, drawChecks, drawPassed, vectors: vectorResults, vectorsPassed });
      return;
    }
    const liquid = await liquidResult;
    for (const from of [other, liquid]) {
      if (!from) continue;
      results.push(...from.results);
      attribChecks.push(...from.attribChecks);
      passed += from.passed;
      attribPassed += from.attribPassed;
    }
    // (in the order the programs were listed, the varying budgets last, whichever part each was compiled in)
    const at = name => order.get(name.replace('attrib budget: ', '')) ?? order.size;
    results.sort((a, b) => at(a.name) - at(b.name));
    attribChecks.sort((a, b) => at(a.name) - at(b.name));
    if (liquid) {
      drawChecks.push(...liquid.drawChecks);
      drawPassed += liquid.drawPassed;
      vectorResults.unshift(...liquid.vectors);
      vectorsPassed += liquid.vectorsPassed;
    }
    // The checks are spread over four pages (or drawn in one): each kind counted, so none is left out unseen. A check added
    // or taken out changes its number here.
    const DRAW_CHECKS = 184, VECTORS = 24, HOST_CHECKS = 29;
    if (!glTracker.isLost()) {
      const mainSelfOk = passed === total &&
        (!other || other.pixels.length === pending.length) &&
        (!liquid || liquid.drawn) &&
        attribChecks.length === passed &&
        attribPassed === attribChecks.length &&
        drawPassed === drawChecks.length &&
        drawChecks.length === DRAW_CHECKS &&
        vectorsPassed === vectorResults.length &&
        vectorResults.length === VECTORS;
      if (!mainSelfOk) {
        const probe = probeGpuReadbackAlive(gl, rawReadPixels);
        if (!probe.alive) {
          glTracker.markLost('silent-gpu-dead:main:rgba=' + probe.rgba.join(',') + ':err=' + probe.glError);
        }
      }
    }
    if (glTracker.isLost()) {
      report = glTracker.report({ passed, total, results });
    } else {
      const hostOutcome = await (hostResult || checkHost());
      if (hostOutcome && hostOutcome.contextLost) {
        report = hostOutcome;
      } else {
        const { hostChecks, hostPassed } = hostOutcome;
        const short = [['draw', drawChecks.length, DRAW_CHECKS], ['vector', vectorResults.length, VECTORS], ['host', hostChecks.length, HOST_CHECKS]]
          .filter(([, ran, all]) => ran !== all).map(([what, ran, all]) => ran + ' of ' + all + ' ' + what + ' checks');
        report = {
          ok: passed === total && (!other || other.pixels.length === pending.length) && (!liquid || liquid.drawn) && attribChecks.length === passed && attribPassed === attribChecks.length && drawPassed === drawChecks.length && drawChecks.length === DRAW_CHECKS && vectorsPassed === vectorResults.length && vectorResults.length === VECTORS && hostPassed === hostChecks.length && hostChecks.length === HOST_CHECKS,
          error: short.length ? 'Not every check ran: ' + short.join(', ') : undefined,
          passed,
          total,
          attribPassed,
          attribTotal: attribChecks.length,
          attribChecks,
          drawPassed,
          drawTotal: drawChecks.length,
          vectorsPassed,
          vectorsTotal: vectorResults.length,
          hostPassed,
          hostTotal: hostChecks.length,
          version: gl.getParameter(gl.VERSION),
          shadingLanguageVersion: gl.getParameter(gl.SHADING_LANGUAGE_VERSION),
          renderer: gl.getParameter(gl.getExtension('WEBGL_debug_renderer_info')?.UNMASKED_RENDERER_WEBGL || gl.RENDERER),
          results,
          drawChecks,
          vectors: vectorResults,
          hostChecks,
        };
      }
    }
  } catch (err) {
    if ((err && err.isContextLost) || glTracker.isLost()) {
      report = glTracker.report({ passed: 0, total: programs.length, results: [] });
    } else {
      throw err;
    }
  }
  async function checkHost() {
    // Real production web/host.js WebGL2 E2E pixel tests (H.layerRender, flipLayerUVs, MB_LAYER_TEX glass donor,
    // H.shaderCreate/Run/Destroy, H.present main-canvas readback, and H.layerDestroy).
    const hostChecks = [];
    let hostPassed = 0;
    let hostTracker = null;
    let hgl = null;
    let rawHostReadPixels = null;
    try {
      const H = globalThis.__mbhost;
      if (!H || typeof H.run !== 'function' || typeof H.layerRender !== 'function') {
        hostChecks.push({ name: 'host:boot', ok: false, error: '__mbhost unavailable' });
      } else {
        H.run('host-e2e', () => {}, () => {}, () => {}, () => {}, () => {});
        const hostCanvas = document.getElementById('c');
        hgl = hostCanvas.getContext('webgl2');
        hostTracker = createContextLossTracker(hostCanvas, hgl, 'host');
        if (hgl && typeof hgl.readPixels === 'function') {
          rawHostReadPixels = hgl.readPixels.bind(hgl);
          hgl.readPixels = (...args) => {
            hostTracker.assertAlive();
            const out = rawHostReadPixels(...args);
            hostTracker.assertAlive();
            return out;
          };
        }
        const INST = 64;
        const LAYER_TEX = 12582912;
        const nearRgba = (a, b, tol = 3) =>
          Math.abs(a[0] - b[0]) <= tol &&
          Math.abs(a[1] - b[1]) <= tol &&
          Math.abs(a[2] - b[2]) <= tol &&
          Math.abs(a[3] - b[3]) <= tol;
        const pxAt = (buf, w, x, y) => {
          const i = (y * w + x) * 4;
          return [buf[i], buf[i + 1], buf[i + 2], buf[i + 3]];
        };
        const drainHostErr = () => {
          if (hostTracker) hostTracker.assertAlive();
          const errs = [];
          if (!hgl) return errs;
          let e;
          while ((e = hgl.getError()) !== hgl.NO_ERROR) {
            if (e === hgl.CONTEXT_LOST_WEBGL && hostTracker) {
              hostTracker.markLost();
              hostTracker.assertAlive();
            }
            errs.push(e);
          }
          return errs;
        };
        const setRect = (arr, idx, x, y, w, h, r, g, b, a) => {
          const o = idx * INST;
          arr[o] = x; arr[o + 1] = y; arr[o + 2] = w; arr[o + 3] = h;
          arr[o + 4] = 0; arr[o + 5] = 0; arr[o + 6] = 0; arr[o + 7] = 0;
          arr[o + 8] = r; arr[o + 9] = g; arr[o + 10] = b; arr[o + 11] = a;
          arr[o + 12] = 0; arr[o + 13] = 0; arr[o + 14] = 0; arr[o + 15] = 1;
          arr[o + 16] = 0; arr[o + 17] = 0; arr[o + 18] = 1e9; arr[o + 19] = 1e9;
          arr[o + 40] = 0; arr[o + 41] = 0; arr[o + 42] = 1e9; arr[o + 43] = 1e9;
        };
        const setLayerImage = (arr, idx, x, y, w, h, layerId, u0, v0, uw, vh) => {
          const o = idx * INST;
          arr[o] = x; arr[o + 1] = y; arr[o + 2] = w; arr[o + 3] = h;
          arr[o + 4] = 0; arr[o + 5] = 4; arr[o + 6] = 0; arr[o + 7] = 0;
          arr[o + 8] = 1; arr[o + 9] = 1; arr[o + 10] = 1; arr[o + 11] = 1;
          arr[o + 12] = u0; arr[o + 13] = v0; arr[o + 14] = uw; arr[o + 15] = vh;
          arr[o + 16] = 0; arr[o + 17] = 0; arr[o + 18] = 1e9; arr[o + 19] = 1e9;
          arr[o + 20] = LAYER_TEX + layerId; arr[o + 21] = 0; arr[o + 22] = 0; arr[o + 23] = 0;
          arr[o + 40] = 0; arr[o + 41] = 0; arr[o + 42] = 1e9; arr[o + 43] = 1e9;
        };
        const setLiquidGlass = (arr, idx, x, y, w, h, rad) => {
          const o = idx * INST;
          arr[o] = x; arr[o + 1] = y; arr[o + 2] = w; arr[o + 3] = h;
          arr[o + 4] = rad; arr[o + 5] = 6; arr[o + 6] = 1.0; arr[o + 7] = 2.0;
          arr[o + 8] = 1.0; arr[o + 9] = 1.0; arr[o + 10] = 1.0; arr[o + 11] = 0.12;
          arr[o + 12] = 0.6; arr[o + 13] = 8.0; arr[o + 14] = 0.0; arr[o + 15] = 1.0;
          arr[o + 16] = 0; arr[o + 17] = 0; arr[o + 18] = 1e9; arr[o + 19] = 1e9;
          arr[o + 20] = -1.0; arr[o + 21] = 10.0; arr[o + 22] = 0.04; arr[o + 23] = 0.0;
          arr[o + 36] = rad; arr[o + 37] = rad; arr[o + 38] = rad; arr[o + 39] = rad;
          arr[o + 40] = 0; arr[o + 41] = 0; arr[o + 42] = 1e9; arr[o + 43] = 1e9;
        };

        drainHostErr();

        // H1: H.layerRender two-tone top-red / bottom-blue + H.layerReadRgba top-down parity
        {
          const buf = new Float64Array(2 * INST);
          setRect(buf, 0, 0, 0, 64, 32, 1, 0, 0, 1);
          setRect(buf, 1, 0, 32, 64, 32, 0, 0, 1, 1);
          const rc = H.layerRender(1, 64, 64, 1.0, buf, 2);
          const rgba = new Uint8Array(64 * 64 * 4);
          const nRead = H.layerReadRgba(1, rgba);
          const top = pxAt(rgba, 64, 32, 8);
          const bot = pxAt(rgba, 64, 32, 56);
          const errs = drainHostErr();
          const ok = rc === 1 && nRead === rgba.byteLength && errs.length === 0 &&
            nearRgba(top, [255, 0, 0, 255]) && nearRgba(bot, [0, 0, 255, 255]);
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:layerRender_and_readRgba', ok, top, bot, rc, nRead, glErrors: errs });
        }

        // H1b: H.viewPlace cuts a video element's corners a little inside its hole's curve (the hole: mb_sd_box, smooth
        // where its radius is positive, circular where negative), a device pixel and a half from it, so wherever the
        // hole lets the element through (its antialiased edge too) the element is there whole: no seam of what is
        // under both between the canvas's edge and the element's
        {
          const vid = H.viewOpen(1, '');
          const els = document.querySelectorAll('video');
          const el = els.length ? els[els.length - 1] : null;
          let ok = vid > 0 && !!el, radii = [], worst = Infinity;
          if (ok) {
            const w = 200, hh = 150, room = Math.min(w, hh) / 2;
            const told = [24, 40, -24, 6];
            H.viewPlace(vid, 10, 10, w, hh, 10, 10, 10 + w, 10 + hh, 1, ...told);
            radii = el.style.borderRadius.split(' ').map((t) => parseFloat(t));
            const gap = 1.5 / (window.devicePixelRatio || 1);
            ok = radii.length === 4 && radii.every((r) => r >= 0);
            for (let i = 0; ok && i < 4; i++) {
              const r = Math.min(Math.abs(told[i]), room), rp = radii[i];
              const sm = told[i] < 0 ? 0 : Math.min(Math.max((room - r) / (0.25 * r), 0), 1);
              const n = 2 + 0.8284271247461903 * sm, R = Math.min(r * (1 + 0.25 * sm), room);
              // (the hole's corner from the box's corner, and how far inside the element's circle each point of it is)
              for (let j = 0; j <= 2000; j++) {
                const th = Math.PI / 2 * j / 2000, c = Math.cos(th), sn = Math.sin(th);
                const rho = R / Math.pow(Math.pow(c, n) + Math.pow(sn, n), 1 / n);
                const x = R - rho * c, y = R - rho * sn;
                if (x < rp && y < rp) worst = Math.min(worst, rp - Math.hypot(rp - x, rp - y) - gap);
              }
              // (round where the hole is, never more than the hole is)
              ok = ok && rp > 0 && rp < r;
            }
            ok = ok && worst >= 0;
            H.viewClose(vid);
          }
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:viewPlace_corners_inside_hole', ok, radii, worst });
        }

        // H2: H.layerRender sampling Layer 1 (full UV) verifies flipLayerUVs keeps top-down orientation
        {
          const buf = new Float64Array(INST);
          setLayerImage(buf, 0, 0, 0, 64, 64, 1, 0, 0, 1, 1);
          const rc = H.layerRender(2, 64, 64, 1.0, buf, 1);
          const rgba = new Uint8Array(64 * 64 * 4);
          const nRead = H.layerReadRgba(2, rgba);
          const top = pxAt(rgba, 64, 32, 8);
          const bot = pxAt(rgba, 64, 32, 56);
          const errs = drainHostErr();
          const ok = rc === 1 && nRead === rgba.byteLength && errs.length === 0 &&
            nearRgba(top, [255, 0, 0, 255]) && nearRgba(bot, [0, 0, 255, 255]);
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:layerRender_flipLayerUVs_full', ok, top, bot, glErrors: errs });
        }

        // H3: H.layerRender sampling Layer 1 top half only (v0=0, vh=0.5) verifies partial UV flip
        {
          const buf = new Float64Array(INST);
          setLayerImage(buf, 0, 0, 0, 64, 64, 1, 0, 0, 1, 0.5);
          const rc = H.layerRender(3, 64, 64, 1.0, buf, 1);
          const rgba = new Uint8Array(64 * 64 * 4);
          const nRead = H.layerReadRgba(3, rgba);
          const top = pxAt(rgba, 64, 32, 8);
          const bot = pxAt(rgba, 64, 32, 56);
          const errs = drainHostErr();
          const ok = rc === 1 && nRead === rgba.byteLength && errs.length === 0 &&
            nearRgba(top, [255, 0, 0, 255]) && nearRgba(bot, [255, 0, 0, 255]);
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:layerRender_flipLayerUVs_subrect', ok, top, bot, glErrors: errs });
        }

        // H4: H.layerRender with Liquid Glass (kind=6) over MB_LAYER_TEX backdrop exercises donor plan + glass refraction
        {
          const buf = new Float64Array(2 * INST);
          setLayerImage(buf, 0, 0, 0, 64, 64, 1, 0, 0, 1, 1);
          setLiquidGlass(buf, 1, 8, 8, 48, 48, 12);
          const rc = H.layerRender(4, 64, 64, 1.0, buf, 2);
          const rgba = new Uint8Array(64 * 64 * 4);
          const nRead = H.layerReadRgba(4, rgba);
          const corner = pxAt(rgba, 64, 9, 9);
          const top = pxAt(rgba, 64, 32, 18);
          const bot = pxAt(rgba, 64, 32, 46);
          const errs = drainHostErr();
          const ok = rc === 1 && nRead === rgba.byteLength && errs.length === 0 &&
            nearRgba(corner, [255, 0, 0, 255]) &&
            top[3] >= 250 && top[0] > top[2] + 40 && top[1] > 10 &&
            bot[3] >= 250 && bot[2] > bot[0] + 40 && bot[1] > 10;
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:layerRender_liquid_glass_donor', ok, corner, top, bot, glErrors: errs });
        }

        // H4b: a layer whose programs are not compiled yet is not waited for: the page's frame that shows it is held and
        // both are drawn once they are, the layer as one drawn there and then.
        {
          const w = 96, h = 80, buf = new Float64Array(5 * INST);
          setLayerImage(buf, 0, 0, 0, w, h, 1, 0, 0, 1, 1);
          for (const [i, kind] of [[1, 2], [2, 0], [3, 5], [4, 10]]) {
            setRect(buf, i, 6 + 18 * i, 10 + 6 * i, 40, 34, 0.2 * i, 0.9 - 0.2 * i, 0.5, 0.6);
            buf.set([9, kind, 1.5, 3], i * INST + 4);
            buf.set([9, 9, 9, 9], i * INST + 36);
          }
          buf[3 * INST + 20] = -41;
          const take = () => {
            const rgba = new Uint8Array(w * h * 4);
            return H.layerReadRgba(41, rgba) === rgba.byteLength ? rgba : null;
          };
          const show = new Float64Array(INST);
          setLayerImage(show, 0, 0, 0, w, h, 41, 0, 0, 1, 1);
          // (as a page's visitor has it: a driven browser draws all at once)
          const driven = Object.getOwnPropertyDescriptor(navigator, 'webdriver');
          Object.defineProperty(navigator, 'webdriver', { value: false, configurable: true });
          const before = H.gpuWaits()[1];
          const rc = H.layerRender(41, w, h, 1.0, buf, 5);
          const said = H.present(show, 1, 1, 1, 1);
          const waited = H.gpuWaits()[1] - before;
          for (let k = 0; k < 1200 && H.isShaderWaiting(); k++) await new Promise((done) => setTimeout(done, 16));
          const drawn = !H.isShaderWaiting(), later = take();
          if (driven) Object.defineProperty(navigator, 'webdriver', driven);
          else delete navigator.webdriver;
          H.layerRender(41, w, h, 1.0, buf, 5);
          const now = take();
          let diff = -1;
          if (later && now) { diff = 0; for (let i = 0; i < now.length; i++) if (later[i] !== now[i]) diff++; }
          const plain = now && now.every((v, i) => v === now[i % 4]);
          const errs = drainHostErr();
          // (a software renderer paces its cold draws in the page's frame alone: its layers are drawn at once)
          const held = said === 'deferred' && waited === 0;
          const ok = rc === 1 && drawn && diff === 0 && !plain && errs.length === 0;
          H.layerDestroy(41);
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:layerRender_held_until_compiled', ok, held, said, waited, diff, glErrors: errs });
        }

        // H4c: a layer not drawn yet shows a glyph and a picture as they were when it was asked for: another put over the
        // glyph in the atlas, the picture let go.
        {
          const w = 48, h = 16, buf = new Float64Array(3 * INST), show = new Float64Array(INST), dot = new Uint8Array(256).fill(255);
          const put = (v) => H.atlasPut(1024, 1024, 16, 16, dot.fill(v));
          const driven = Object.getOwnPropertyDescriptor(navigator, 'webdriver');
          const take = (id) => {
            const rgba = new Uint8Array(w * h * 4);
            return H.layerReadRgba(id, rgba) === rgba.byteLength ? [8, 24, 40].map((x) => rgba[(8 * w + x) * 4 + 3]) : [];
          };
          setRect(buf, 0, 0, 0, 16, 16, 1, 1, 1, 1);
          setRect(buf, 1, 16, 0, 16, 16, 1, 1, 1, 1);
          setRect(buf, 2, 32, 0, 16, 16, 1, 1, 1, 1);
          for (const [i, kind] of [1, 7, 11].entries()) { buf[i * INST + 5] = kind; buf.set([1024, 1024, 16, 16], i * INST + 12); }
          const box = new Float64Array(INST);
          setRect(box, 0, 0, 0, w, h, 1, 1, 1, 1);
          H.layerRender(42, w, h, 1.0, box, 1);
          take(42);
          setLayerImage(show, 0, 0, 0, w, h, 42, 0, 0, 1, 1);
          put(255);
          Object.defineProperty(navigator, 'webdriver', { value: false, configurable: true });
          const rc = H.layerRender(43, w, h, 1.0, buf, 3) + H.layerRender(44, w, h, 1.0, show, 1);
          const waits = !H.layerReady(43) && !H.layerReady(44);
          put(0);
          H.layerDestroy(42);
          if (driven) Object.defineProperty(navigator, 'webdriver', driven);
          else delete navigator.webdriver;
          const seen = [...take(43), ...take(44)];
          const errs = drainHostErr();
          H.layerDestroy(43);
          H.layerDestroy(44);
          const ok = rc === 2 && seen.length === 6 && seen.every((v) => v === 255) && errs.length === 0;
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:layerRender_shows_what_was_there', ok, waits, seen, glErrors: errs });
        }

        // A 2x4 black-over-red source has 0 at the top, 1/2 at the last
        // level, and 1/4 halfway from level 1 to 2. Include the GL Y flip.
        {
          const src = H.shaderCreate(102, 'vec4 invar_frag(vec2 uv) { return vec4(step(0.5, uv.y), 0.0, 0.0, 1.0); }');
          const probe = H.shaderCreate(103, 'vec4 invar_frag(vec2 uv) { vec2 p = vec2(0.25, 0.0); return vec4(invar_tex0_lod(p, 0.0).r, invar_tex1_lod(p, 2.0).r, invar_tex2_lod(p, 1.5).r, invar_tex3_lod(p, 2.0).a); }');
          const inputs = new Int32Array(4).fill(LAYER_TEX + 6);
          const rgba = new Uint8Array(4);
          const passed = src && probe && H.shaderRun(102, 6, 2, 4, [], 0, [], 0, 2) &&
            H.shaderRun(103, 7, 1, 1, [], 0, inputs, 4, 0) && H.layerReadRgba(7, rgba) === 4 &&
            nearRgba(rgba, [0, 128, 64, 255]);
          H.layerDestroy(6);
          H.layerDestroy(7);
          H.shaderDestroy(102);
          H.shaderDestroy(103);
          const errs = drainHostErr();
          const ok = !!passed && !errs.length;
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:shader_explicit_lod', ok, rgba: [...rgba], glErrors: errs });
        }

        // A minified 8x8 stripe pattern must still sample the first black
        // texel on all four ordinary inputs. Every lower mip is half red.
        {
          const src = H.shaderCreate(104, 'vec4 invar_frag(vec2 uv) { return vec4(step(0.5, fract(uv.y * 4.0)), 0.0, 0.0, 1.0); }');
          const probe = H.shaderCreate(105, 'vec4 invar_frag(vec2 uv) { vec2 p = uv * 2.0 - vec2(0.9375, 0.9375); return vec4(invar_tex0(p).r, invar_tex1(p).r, invar_tex2(p).r, 1.0 - invar_tex3(p).r); }');
          const inputs = new Int32Array(4).fill(LAYER_TEX + 6);
          const rgba = new Uint8Array(4);
          const passed = src && probe && H.shaderRun(104, 6, 8, 8, [], 0, [], 0, 2) &&
            H.shaderRun(105, 7, 1, 1, [], 0, inputs, 4, 0) && H.layerReadRgba(7, rgba) === 4 &&
            nearRgba(rgba, [0, 0, 0, 255]);
          H.layerDestroy(6);
          H.layerDestroy(7);
          H.shaderDestroy(104);
          H.shaderDestroy(105);
          const errs = drainHostErr();
          const ok = !!passed && !errs.length;
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:shader_level_zero', ok, rgba: [...rgba], glErrors: errs });
        }

        // H5: H.shaderCreate + H.shaderRun sampling Layer 1 via invar_tex0/invar_u + main-canvas H.present + destroy cleanup
        {
          const shOk = H.shaderCreate(
            101,
            'vec4 invar_frag(vec2 uv) {\\n  vec4 c = invar_tex0(uv);\\n  return vec4(c.b, invar_u(0).g, c.r, 1.0);\\n}\\n'
          );
          const runOk = H.shaderRun(
            101,
            5,
            64,
            64,
            new Float64Array([0, 0.5, 0, 1]),
            4,
            new Int32Array([LAYER_TEX + 1]),
            1,
            0
          );
          const rgba = new Uint8Array(64 * 64 * 4);
          const nRead = H.layerReadRgba(5, rgba);
          const top = pxAt(rgba, 64, 32, 8);
          const bot = pxAt(rgba, 64, 32, 56);

          // Exercise main-canvas H.present sampling Layer 1 and read back main canvas synchronously.
          const presentBuf = new Float64Array(INST);
          const cw = Math.max(1, hostCanvas.width);
          const ch = Math.max(1, hostCanvas.height);
          const sc = (typeof H.scale === 'function' && H.scale() > 0) ? H.scale() : (window.devicePixelRatio || 1);
          setLayerImage(presentBuf, 0, 0, 0, cw / sc, ch / sc, 1, 0, 0, 1, 1);
          H.present(presentBuf, 1, 0, 0, 0);
          const mainTop = new Uint8Array(4);
          const mainBot = new Uint8Array(4);
          hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
          hgl.readPixels(Math.floor(cw / 2), ch - 1 - Math.floor(ch * 0.15), 1, 1, hgl.RGBA, hgl.UNSIGNED_BYTE, mainTop);
          hgl.readPixels(Math.floor(cw / 2), ch - 1 - Math.floor(ch * 0.85), 1, 1, hgl.RGBA, hgl.UNSIGNED_BYTE, mainBot);

          for (const lid of [1, 2, 3, 4, 5]) H.layerDestroy(lid);
          H.shaderDestroy(101);
          const afterDestroy = H.layerReadRgba(1, rgba);
          const errs = drainHostErr();
          const ok = shOk === 1 && runOk === 1 && nRead === rgba.byteLength && afterDestroy === 0 && errs.length === 0 &&
            nearRgba(top, [0, 128, 255, 255]) && nearRgba(bot, [255, 128, 0, 255]) &&
            nearRgba(mainTop, [255, 0, 0, 255]) && nearRgba(mainBot, [0, 0, 255, 255]);
          if (ok) hostPassed++;
          hostChecks.push({
            name: 'host:shader_run_present_and_destroy',
            ok,
            top,
            bot,
            mainTop: [...mainTop],
            mainBot: [...mainBot],
            afterDestroy,
            glErrors: errs,
          });
        }
        // The solid red picture and a red rect paint identical pixels between shared frosted panes.
        // Giving the second pane a fresh capture must expose red from the intervening draw.
        {
          const red = new Float64Array(INST);
          setRect(red, 0, 0, 0, 8, 8, 1, 0, 0, 1);
          const ready = H.layerRender(31, 8, 8, 1, red, 1);
          const cw = hostCanvas.width, ch = hostCanvas.height;
          const scale = (typeof H.scale === 'function' && H.scale() > 0) ? H.scale() : (window.devicePixelRatio || 1);
          const w = cw / scale, h = ch / scale;
          const frame = new Float64Array(3 * INST);
          for (const i of [0, 2]) {
            const size = i === 0 ? 0.8 : 0.4;
            setRect(frame, i, w * (1 - size) / 2, h * (1 - size) / 2, w * size, h * size, 0.1, 0.1, 0.12, 0.1);
            frame.set([5, 1, 2], i * INST + 5);
            frame[i * INST + 20] = -31;
          }
          // Warm kind=5 (frosted glass) synchronously so parallel shader compilation does not defer H.present.
          const warm = H.layerRender(32, cw, ch, scale, frame, 1);
          H.layerReadRgba(32, new Uint8Array(cw * ch * 4));
          H.layerDestroy(32);
          const draw = () => {
            H.renderDirty(0, 0, -1, -1);
            H.present(frame, 3, 0.9, 0.9, 0.9);
            const pixels = new Uint8Array(cw * ch * 4);
            hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
            hgl.readPixels(0, 0, cw, ch, hgl.RGBA, hgl.UNSIGNED_BYTE, pixels);
            return pixels;
          };
          setRect(frame, 1, w * 0.375, h * 0.375, w / 4, h / 4, 1, 0, 0, 1);
          const reference = draw();
          setLayerImage(frame, 1, w * 0.375, h * 0.375, w / 4, h / 4, 31, 0, 0, 1, 1);
          const shared = draw();
          frame[2 * INST + 20] = -32;
          const fresh = draw();
          H.layerDestroy(31);
          const errs = drainHostErr();
          const ok = ready === 1 && warm === 1 && errs.length === 0 && shared.every((v, i) => v === reference[i]) &&
            fresh.some((v, i) => v !== reference[i]);
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:shared_frosted_picture', ok, glErrors: errs });
        }

        // Check 5b: a dark picture with a light 0.5pt edge it took in (view_host.pion picture_take_ring: p.z its width,
        // col.rgb its colour, pad.y its alpha), on white at 2x (W = 1px), its 16pt squircle edge cut once: nothing from
        // the border's middle out darker than the border; the picture under a ring of its own (two passes of one edge)
        // darker there. Drawn into layers (H.layerRender: compiled at once, at its own scale, whatever the page's pixel
        // ratio or asynchronous shader compiling), the page's canvas left as it was.
        {
          const darkInst = new Float64Array(INST);
          darkInst[2] = 32; darkInst[3] = 32; darkInst[5] = 0;
          darkInst[8] = 40 / 255; darkInst[9] = 44 / 255; darkInst[10] = 47 / 255; darkInst[11] = 1.0;
          darkInst[18] = 32; darkInst[19] = 32;
          const ldOk = H.layerRender(8, 64, 64, 2.0, darkInst, 1);
          const sc = 2.0, lw = 100, lh = 80, pw = lw * sc, ph = lh * sc;
          const bx = 6, by = 6, bw = lw - 12, bh = lh - 12, rad = 16, ew = 0.5;
          const sqSd = (px, py, hx, hy, r) => {
            const R = Math.min(r * 1.25, Math.min(hx, hy));
            const qx = Math.abs(px) - hx + R, qy = Math.abs(py) - hy + R;
            const mx = Math.max(qx, 0), my = Math.max(qy, 0);
            if (Math.min(mx, my) <= 0) return Math.hypot(mx, my) + Math.min(Math.max(qx, qy), 0) - R;
            const hi = Math.max(mx, my), t = Math.min(mx, my) / hi;
            const A = 1.0000098 + t * (-0.00106380035 + t * (0.0390446602 + t * (1.21491043 + t * (-1.49650831 + t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
            const B = 1.00001404 + t * (-0.00136262193 + t * (0.039570688 + t * (0.648050719 + t * (-0.725922772 + t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
            return hi * A - R * B;
          };
          const floorRgb = [223, 224, 226];
          const res = [];
          for (let pass = 0; pass < 2; pass++) {
            const n = pass === 0 ? 3 : 2;
            const buf = new Float64Array(n * INST);
            buf[2] = lw; buf[3] = lh; buf[8] = 1; buf[9] = 1; buf[10] = 1; buf[11] = 1; buf[18] = lw; buf[19] = lh;
            const P = INST;
            buf[P + 0] = bx; buf[P + 1] = by; buf[P + 2] = bw; buf[P + 3] = bh; buf[P + 5] = 4;
            buf[P + 8] = 1; buf[P + 9] = 1; buf[P + 10] = 1; buf[P + 11] = 1;
            buf[P + 12] = 0; buf[P + 13] = 0; buf[P + 14] = 1; buf[P + 15] = 1;
            buf[P + 18] = lw; buf[P + 19] = lh; buf[P + 20] = LAYER_TEX + 8;
            buf[P + 4] = buf[P + 36] = buf[P + 37] = buf[P + 38] = buf[P + 39] = rad;
            if (pass === 0) {
              const R = 2 * INST;
              buf[R + 0] = bx; buf[R + 1] = by; buf[R + 2] = bw; buf[R + 3] = bh; buf[R + 5] = 0; buf[R + 6] = ew;
              buf[R + 12] = 223 / 255; buf[R + 13] = 224 / 255; buf[R + 14] = 226 / 255; buf[R + 15] = 1;
              buf[R + 18] = lw; buf[R + 19] = lh;
              buf[R + 4] = buf[R + 36] = buf[R + 37] = buf[R + 38] = buf[R + 39] = rad;
            } else {
              buf[P + 6] = ew; buf[P + 8] = 223 / 255; buf[P + 9] = 224 / 255; buf[P + 10] = 226 / 255; buf[P + 21] = 1;
            }
            const rc = H.layerRender(9, pw, ph, sc, buf, n);
            const px = new Uint8Array(pw * ph * 4);
            const nRead = H.layerReadRgba(9, px);
            H.layerDestroy(9);
            let dark = 0, lo = 255;
            for (let y = 0; y < ph; y++) {
              for (let x = 0; x < pw; x++) {
                const sd = sqSd((x + 0.5) / sc - (bx + bw / 2), (y + 0.5) / sc - (by + bh / 2), bw / 2, bh / 2, rad) * sc;
                if (sd < -ew * sc + 0.5 || sd > 2.0) continue;
                const i = 4 * (y * pw + x);
                for (let c = 0; c < 3; c++) {
                  if (px[i + c] < lo) lo = px[i + c];
                  if (px[i + c] < floorRgb[c] - 1) dark++;
                }
              }
            }
            const ci = 4 * (Math.floor((by + bh / 2) * sc) * pw + Math.floor((bx + bw / 2) * sc));
            res.push({ rc, read: nRead === px.byteLength, dark, lo, centre: [px[ci], px[ci + 1], px[ci + 2]] });
          }
          H.layerDestroy(8);
          const errs = drainHostErr();
          const centreOk = (r) => Math.abs(r.centre[0] - 40) <= 1 && Math.abs(r.centre[1] - 44) <= 1 && Math.abs(r.centre[2] - 47) <= 1;
          const ok = ldOk === 1 && errs.length === 0 && res.every((r) => r.rc === 1 && r.read && centreOk(r)) &&
            res[0].dark > 0 && res[1].dark === 0 && res[1].lo >= 222;
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:kind4_picture_takes_ring', ok, twoPasses: res[0], onePass: res[1], glErrors: errs });
        }

        // Check 6: real web/host.js kind == 4 template alpha-mask tint (pad.z = -1.0) & multiply tint (pad.z = 0.0).
        {
          const maskInst = new Float64Array(2 * INST);
          maskInst[0] = 0; maskInst[1] = 0; maskInst[2] = 16; maskInst[3] = 32; maskInst[5] = 0; maskInst[11] = 1.0;
          maskInst[18] = 32; maskInst[19] = 32;
          maskInst[INST + 0] = 16; maskInst[INST + 1] = 0; maskInst[INST + 2] = 16; maskInst[INST + 3] = 32; maskInst[INST + 5] = 0; maskInst[INST + 11] = 0.5;
          maskInst[INST + 18] = 32; maskInst[INST + 19] = 32;
          const whiteInst = new Float64Array(INST);
          whiteInst[0] = 0; whiteInst[1] = 0; whiteInst[2] = 32; whiteInst[3] = 32; whiteInst[5] = 0;
          whiteInst[8] = 1.0; whiteInst[9] = 1.0; whiteInst[10] = 1.0; whiteInst[11] = 1.0;
          whiteInst[18] = 32; whiteInst[19] = 32;
          const lmOk = H.layerRender(6, 64, 64, 2.0, maskInst, 2);
          const lwOk = H.layerRender(7, 64, 64, 2.0, whiteInst, 1);
          // (read, so that they are drawn now: a frame that shows a layer still waiting for its programs is held)
          for (const id of [6, 7]) H.layerReadRgba(id, new Uint8Array(64 * 64 * 4));

          const cw = hostCanvas.width || 160;
          const ch = hostCanvas.height || 120;
          const dpr = Math.max(1, window.devicePixelRatio || 1);
          const lpw = cw / dpr;
          const lph = ch / dpr;
          const tintBuf = new Float64Array(2 * INST);
          // Left half of viewport: black alpha-mask tinted red (240, 48, 32, 255) via pad.z = -1.0.
          tintBuf[0] = 0; tintBuf[1] = 0; tintBuf[2] = lpw * 0.5; tintBuf[3] = lph; tintBuf[5] = 4;
          tintBuf[8] = 240 / 255; tintBuf[9] = 48 / 255; tintBuf[10] = 32 / 255; tintBuf[11] = 1.0;
          tintBuf[12] = 0; tintBuf[13] = 0; tintBuf[14] = 1; tintBuf[15] = 1;
          tintBuf[18] = lpw; tintBuf[19] = lph;
          tintBuf[20] = LAYER_TEX + 6; tintBuf[22] = -1.0;
          // Right half of viewport: white layer modulated by (32, 200, 96, 128) via pad.z = 0.0.
          tintBuf[INST + 0] = lpw * 0.5; tintBuf[INST + 1] = 0; tintBuf[INST + 2] = lpw * 0.5; tintBuf[INST + 3] = lph; tintBuf[INST + 5] = 4;
          tintBuf[INST + 8] = 32 / 255; tintBuf[INST + 9] = 200 / 255; tintBuf[INST + 10] = 96 / 255; tintBuf[INST + 11] = 128 / 255;
          tintBuf[INST + 12] = 0; tintBuf[INST + 13] = 0; tintBuf[INST + 14] = 1; tintBuf[INST + 15] = 1;
          tintBuf[INST + 18] = lpw; tintBuf[INST + 19] = lph;
          tintBuf[INST + 20] = LAYER_TEX + 7; tintBuf[INST + 22] = 0.0;
          H.present(tintBuf, 2, 0, 0, 0);
          const pxLeft = new Uint8Array(4);
          const pxRight = new Uint8Array(4);
          const pxMul = new Uint8Array(4);
          hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
          const cy = Math.floor(ch * 0.5);
          hgl.readPixels(Math.floor(cw * 0.125), cy, 1, 1, hgl.RGBA, hgl.UNSIGNED_BYTE, pxLeft);
          hgl.readPixels(Math.floor(cw * 0.375), cy, 1, 1, hgl.RGBA, hgl.UNSIGNED_BYTE, pxRight);
          hgl.readPixels(Math.floor(cw * 0.75), cy, 1, 1, hgl.RGBA, hgl.UNSIGNED_BYTE, pxMul);
          H.layerDestroy(6);
          H.layerDestroy(7);
          const errs = drainHostErr();
          const ok = lmOk === 1 && lwOk === 1 && errs.length === 0 &&
            nearRgba(pxLeft, [240, 48, 32, 255], 4) &&
            nearRgba(pxRight, [120, 24, 16, 255], 4) &&
            nearRgba(pxMul, [16, 100, 48, 255], 4);
          if (ok) hostPassed++;
          hostChecks.push({
            name: 'host:kind4_template_and_multiply_tint',
            ok,
            pxLeft: [...pxLeft],
            pxRight: [...pxRight],
            pxMul: [...pxMul],
            glErrors: errs,
          });
        }
        // Check 7: real web/host.js bubble-tail liquid glass routing (slot 23 = -1 / -2 -> ONE_KIND=13, never 18/19).
        {
          const BW = 96, BH = 64;
          const drawBubble = (lid, padW, alpha) => {
            const buf = new Float64Array(2 * INST);
            // Solid dark background
            buf[0] = 0; buf[1] = 0; buf[2] = BW; buf[3] = BH; buf[5] = 0;
            buf[8] = 16 / 255; buf[9] = 20 / 255; buf[10] = 28 / 255; buf[11] = 1.0;
            buf[18] = BW; buf[19] = BH;
            // Liquid bubble at x=12, y=12, w=52, h=36 (right tail protrudes to x~67, y~47; left tail to x~9, y~47)
            const o = INST;
            buf[o + 0] = 12; buf[o + 1] = 12; buf[o + 2] = 52; buf[o + 3] = 36;
            buf[o + 4] = 14; buf[o + 5] = 6; buf[o + 6] = 1.2; buf[o + 7] = 4.0;
            buf[o + 8] = 1.0; buf[o + 9] = 1.0; buf[o + 10] = 1.0; buf[o + 11] = alpha;
            buf[o + 12] = 0.6; buf[o + 13] = 6.0; buf[o + 14] = 0.0; buf[o + 15] = 1.0;
            buf[o + 18] = BW; buf[o + 19] = BH;
            buf[o + 20] = -1; buf[o + 21] = 4.0; buf[o + 22] = 0.0; buf[o + 23] = padW;
            buf[o + 36] = 14; buf[o + 37] = 14; buf[o + 38] = 14; buf[o + 39] = 14;
            const rOk = H.layerRender(lid, BW, BH, 1.0, buf, 2);
            const rgba = new Uint8Array(BW * BH * 4);
            H.layerReadRgba(lid, rgba);
            H.layerDestroy(lid);
            return { rOk, rgba };
          };
          const noTail = drawBubble(8, 0.0, 0.50);
          const regRightTail = drawBubble(9, -1.0, 0.50);
          const clrRightTail = drawBubble(10, -1.0, 0.102);
          const regLeftTail = drawBubble(11, -2.0, 0.50);
          const bgRight = pxAt(noTail.rgba, BW, 66, 47);
          const tailRegR = pxAt(regRightTail.rgba, BW, 66, 47);
          const tailClrR = pxAt(clrRightTail.rgba, BW, 66, 47);
          const bgLeft = pxAt(noTail.rgba, BW, 9, 47);
          const tailRegL = pxAt(regLeftTail.rgba, BW, 9, 47);
          const errs = drainHostErr();
          const ok = noTail.rOk === 1 && regRightTail.rOk === 1 && clrRightTail.rOk === 1 && regLeftTail.rOk === 1 &&
            errs.length === 0 &&
            nearRgba(bgRight, [16, 20, 28, 255], 4) &&
            nearRgba(bgLeft, [16, 20, 28, 255], 4) &&
            tailRegR[0] > bgRight[0] + 60 &&
            tailClrR[0] > bgRight[0] + 20 &&
            tailRegL[0] > bgLeft[0] + 60;
          if (ok) hostPassed++;
          hostChecks.push({
            name: 'host:liquid_bubble_tail_routing',
            ok,
            bgRight,
            tailRegR,
            tailClrR,
            bgLeft,
            tailRegL,
            glErrors: errs,
          });
        }
        // Check 8: partial redraw ground clear must not depend on stale GL program (text/shape/empty) and must preserve pixels outside dirty rect.
        {
          const cw = hostCanvas.width || 160;
          const ch = hostCanvas.height || 120;
          const dpr = Math.max(1, window.devicePixelRatio || 1);
          const lpw = cw / dpr;
          const lph = ch / dpr;
          const gr = 18 / 255, gg = 24 / 255, gb = 26 / 255;
          const makePartialFrame = (trailKind, withDirtyMarker = false) => {
            const count = withDirtyMarker ? 4 : 3;
            const buf = new Float64Array(count * INST);
            // 0: full-viewport ground rect matching (gr, gg, gb) so isRedundantClearRect skips it
            buf[0] = 0; buf[1] = 0; buf[2] = lpw; buf[3] = lph; buf[5] = 0;
            buf[8] = gr; buf[9] = gg; buf[10] = gb; buf[11] = 1.0;
            buf[18] = lpw; buf[19] = lph;
            // 1: opaque red marker in top-left quadrant (outside bottom-half dirty rect)
            const o1 = INST;
            buf[o1 + 0] = 0; buf[o1 + 1] = 0; buf[o1 + 2] = lpw * 0.25; buf[o1 + 3] = lph * 0.25; buf[o1 + 5] = 0;
            buf[o1 + 8] = 220 / 255; buf[o1 + 9] = 64 / 255; buf[o1 + 10] = 48 / 255; buf[o1 + 11] = 1.0;
            buf[o1 + 18] = lpw; buf[o1 + 19] = lph;
            // 2: optional green marker covering the dirty-rect sample point so n=0 clear is genuinely observable
            let trailIdx = 2;
            if (withDirtyMarker) {
              const om = 2 * INST;
              buf[om + 0] = 0; buf[om + 1] = lph * 0.5; buf[om + 2] = lpw * 0.5; buf[om + 3] = lph * 0.5; buf[om + 5] = 0;
              buf[om + 8] = 40 / 255; buf[om + 9] = 220 / 255; buf[om + 10] = 80 / 255; buf[om + 11] = 1.0;
              buf[om + 18] = lpw; buf[om + 19] = lph;
              trailIdx = 3;
            }
            // trailing non-rect instance in bottom-right of dirty rect (leaves progs[trailKind] bound)
            const ot = trailIdx * INST;
            buf[ot + 0] = lpw * 0.65; buf[ot + 1] = lph * 0.65; buf[ot + 2] = 16; buf[ot + 3] = 16; buf[ot + 5] = trailKind;
            buf[ot + 8] = 1.0; buf[ot + 9] = 1.0; buf[ot + 10] = 1.0; buf[ot + 11] = 1.0;
            buf[ot + 18] = lpw; buf[ot + 19] = lph;
            return { buf, n: count };
          };
          const fText = makePartialFrame(7, false);
          const fShape = makePartialFrame(11, false);
          const fDirtyMarker = makePartialFrame(7, true);
          const readGl = (gx, gy) => {
            const p = new Uint8Array(4);
            hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
            hgl.readPixels(gx, gy, 1, 1, hgl.RGBA, hgl.UNSIGNED_BYTE, p);
            return [...p];
          };
          // Keep host E2E presents synchronous (matching offscreen render harness) so slow software WebGL2
          // runners never defer first-seen shader kinds (7, 11) past synchronous readPixels.
          const prevMbRender = globalThis.__mbrender;
          globalThis.__mbrender = true;
          try {
            const dirtyX = Math.floor(cw * 0.25);
            const dirtyY = Math.floor(ch * 0.25); // bottom half (logical y in [0.5*lph, lph])
            const markerX = Math.floor(cw * 0.125);
            const markerY = Math.floor(ch * 0.875); // top-left (logical y in [0, 0.25*lph])

            // Warm both kind=7 and kind=11 shaders on whole frames
            H.renderDirty(0, 0, -1, -1);
            H.present(fShape.buf, fShape.n, gr, gg, gb);
            H.renderDirty(0, 0, -1, -1);
            H.present(fText.buf, fText.n, gr, gg, gb);

            // Build cv baseline via first dirty call (ends with text program bound)
            H.renderDirty(0, lph * 0.5, lpw, lph * 0.5);
            H.present(fText.buf, fText.n, gr, gg, gb);

            // Partial redraw immediately after text program
            H.renderDirty(0, lph * 0.5, lpw, lph * 0.5);
            H.present(fText.buf, fText.n, gr, gg, gb);
            const pxAfterText = readGl(dirtyX, dirtyY);
            const markerAfterText = readGl(markerX, markerY);

            // Partial redraw ending on vector shape program (kind=11), followed by another partial redraw
            H.renderDirty(0, lph * 0.5, lpw, lph * 0.5);
            H.present(fShape.buf, fShape.n, gr, gg, gb);
            H.renderDirty(0, lph * 0.5, lpw, lph * 0.5);
            H.present(fShape.buf, fShape.n, gr, gg, gb);
            const pxAfterShape = readGl(dirtyX, dirtyY);

            // Paint a green marker inside the dirty rect first so n=0 partial clear is genuinely verified
            H.renderDirty(0, lph * 0.5, lpw, lph * 0.5);
            H.present(fDirtyMarker.buf, fDirtyMarker.n, gr, gg, gb);
            const pxBeforeEmpty = readGl(dirtyX, dirtyY);

            // Partial redraw with n=0 must clear the green marker to ground, preserve outside red marker, and leave SCISSOR_TEST off
            H.renderDirty(0, lph * 0.5, lpw, lph * 0.5);
            H.present(new Float64Array(0), 0, gr, gg, gb);
            const pxEmptyDirty = readGl(dirtyX, dirtyY);
            const markerEmpty = readGl(markerX, markerY);
            const scissorAfterEmpty = hgl.isEnabled(hgl.SCISSOR_TEST);

            const errs = drainHostErr();
            const expectedGround = [18, 24, 26, 255];
            const expectedMarker = [220, 64, 48, 255];
            const expectedDirtyMarker = [40, 220, 80, 255];
            const ok = errs.length === 0 &&
              nearRgba(pxAfterText, expectedGround, 1) &&
              nearRgba(markerAfterText, expectedMarker, 2) &&
              nearRgba(pxAfterShape, expectedGround, 1) &&
              nearRgba(pxBeforeEmpty, expectedDirtyMarker, 2) &&
              nearRgba(pxEmptyDirty, expectedGround, 1) &&
              nearRgba(markerEmpty, expectedMarker, 2) &&
              scissorAfterEmpty === false;
            if (ok) hostPassed++;
            hostChecks.push({
              name: 'host:partial_redraw_ground_clear',
              ok,
              top: pxAfterText,
              bot: pxEmptyDirty,
              pxAfterText,
              markerAfterText,
              pxAfterShape,
              pxBeforeEmpty,
              pxEmptyDirty,
              markerEmpty,
              scissorAfterEmpty,
              glErrors: errs,
            });
            // A native view's hole (kind 9) drawn as a frame is, through host.js's own run of holes (drawRun between
            // blendFunc(ZERO, ONE_MINUS_SRC_ALPHA) and back): its corner antialiased (alpha strictly between 0 and
            // 255 where the curve crosses a pixel), its middle clear, and boxes after it blended as before (ONE,
            // ONE_MINUS_SRC_ALPHA): a half-transparent red over the hole and over the white ground.
            {
              const hx = lpw * 0.1 + 0.3, hy = lph * 0.1 + 0.6, hw = lpw * 0.6, hh = lph * 0.6;
              const rad = Math.min(hw, hh) * 0.4;
              const frame = new Float64Array(3 * INST);
              frame[0] = hx; frame[1] = hy; frame[2] = hw; frame[3] = hh; frame[4] = rad; frame[5] = 9;
              frame[11] = 1; frame[18] = lpw; frame[19] = lph; frame[20] = 8388608 + 1;
              frame[36] = frame[37] = frame[38] = frame[39] = rad;
              const box = (i, x, y) => {
                const o = i * INST;
                frame[o] = x; frame[o + 1] = y; frame[o + 2] = lpw * 0.1; frame[o + 3] = lph * 0.1; frame[o + 5] = 0;
                frame[o + 8] = 0.8; frame[o + 9] = 0.2; frame[o + 10] = 0.1; frame[o + 11] = 0.5;
                frame[o + 18] = lpw; frame[o + 19] = lph;
              };
              box(1, hx + hw * 0.6, hy + hh * 0.4);
              box(2, lpw * 0.85, lph * 0.85);
              H.renderDirty(0, 0, -1, -1);
              H.present(frame, 3, 1, 1, 1);
              const px = new Uint8Array(cw * ch * 4);
              hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
              hgl.readPixels(0, 0, cw, ch, hgl.RGBA, hgl.UNSIGNED_BYTE, px);
              // (top down, in pixels)
              const at = (x, y) => pxAt(px, cw, Math.floor(x * dpr), ch - 1 - Math.floor(y * dpr));
              let partial = 0;
              const x0 = Math.ceil(hx * dpr) + 1, y0 = Math.ceil(hy * dpr) + 1, reach = Math.ceil(rad * 1.3 * dpr);
              for (let y = y0; y < y0 + reach; y++) {
                for (let x = x0; x < x0 + reach; x++) {
                  const a = pxAt(px, cw, x, ch - 1 - y)[3];
                  if (a > 0 && a < 255) partial++;
                }
              }
              const middle = at(hx + hw * 0.3, hy + hh * 0.5);
              const overHole = at(hx + hw * 0.65, hy + hh * 0.45);
              const overGround = at(lpw * 0.9, lph * 0.9);
              const errs = drainHostErr();
              const ok = errs.length === 0 && partial >= 8 && nearRgba(middle, [0, 0, 0, 0], 0) &&
                nearRgba(overHole, [102, 26, 13, 128], 2) && nearRgba(overGround, [230, 153, 140, 255], 2);
              // (the view seen in part, its alpha 0.5 as a fade is on its way: half of what is under it left)
              frame[11] = 0.5;
              H.renderDirty(0, 0, -1, -1);
              H.present(frame, 3, 1, 1, 1);
              hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
              hgl.readPixels(0, 0, cw, ch, hgl.RGBA, hgl.UNSIGNED_BYTE, px);
              const half = at(hx + hw * 0.3, hy + hh * 0.5), halfErrs = drainHostErr();
              const halfOk = halfErrs.length === 0 && nearRgba(half, [128, 128, 128, 128], 1);
              if (halfOk) hostPassed++;
              hostChecks.push({ name: 'host:present_hole_half_there', ok: halfOk, half, glErrors: halfErrs });
              if (ok) hostPassed++;
              hostChecks.push({ name: 'host:present_hole_destination_out', ok, cw, ch, partial, middle, overHole, overGround, glErrors: errs });
            }
            // A 30px fade sampled at 1/4 and 3/4. Change only the top edge, keeping the left linear.
            const frame = new Float64Array(INST);
            setRect(frame, 0, 0, 0, 52 / dpr, 52 / dpr, 1, 1, 1, 1);
            frame[53] = frame[57] = 30 / dpr;
            const drawFade = (whole) => {
              H.renderDirty(0, 0, whole ? -1 : 53 / dpr, whole ? -1 : 31 / dpr);
              H.present(frame, 1, 0, 0, 0);
            };
            const readFrame = () => {
              const pixels = new Uint8Array(cw * ch * 4);
              hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
              hgl.readPixels(0, 0, cw, ch, hgl.RGBA, hgl.UNSIGNED_BYTE, pixels);
              return pixels;
            };
            drawFade(true);
            drawFade(false); // build the retained canvas
            const first = readFrame();
            const linear = [pxAt(first, cw, 48, ch - 8)[0], pxAt(first, cw, 48, ch - 23)[0]];
            frame[53] = -30 / dpr;
            hgl.scissor(0, 0, cw, ch);
            drawFade(false);
            const scissor = Array.from(hgl.getParameter(hgl.SCISSOR_BOX));
            const partial = readFrame();
            drawFade(true);
            const cold = readFrame();
            const smooth = [pxAt(partial, cw, 48, ch - 8)[0], pxAt(partial, cw, 48, ch - 23)[0]];
            const corner = pxAt(partial, cw, 7, ch - 8)[0];
            let diffPixels = 0;
            for (let i = 0; i < partial.length; i += 4) {
              if (partial[i] !== cold[i] || partial[i + 1] !== cold[i + 1] ||
                  partial[i + 2] !== cold[i + 2] || partial[i + 3] !== cold[i + 3]) diffPixels++;
            }
            // The smooth top ramp is complete here. Its linear left neighbor must remain bit-exact.
            const leftUnchanged = first.subarray((ch - 48) * cw * 4, (ch - 32) * cw * 4)
                .every((v, i) => v === cold[(ch - 48) * cw * 4 + i]);
            const levels = new Set();
            for (let x = 32; x < 48; x++) levels.add(pxAt(partial, cw, x, ch - 8)[0]);
            const fadeErrors = drainHostErr();
            const fadeOk = fadeErrors.length === 0 && diffPixels === 0 && leftUnchanged && levels.size > 1 &&
              scissor[2] > 0 && scissor[2] < cw && scissor[3] > 0 && scissor[3] < ch &&
              Math.abs(linear[0] - 64) <= 1 && Math.abs(linear[1] - 191) <= 1 &&
              Math.abs(smooth[0] - 67) <= 1 && Math.abs(smooth[1] - 242) <= 1 && Math.abs(corner - 17) <= 1;
            if (fadeOk) hostPassed++;
            hostChecks.push({ name: 'host:smooth_fades_partial', ok: fadeOk, linear, smooth, corner,
                              scissor, diffPixels, leftUnchanged, levels: [...levels], glErrors: fadeErrors });

            // A picture (kind 4, its own ONE_KIND=4 program) fades on the same curve as a box, dithered alike: a white
            // picture is byte for byte the white box, its levels spread across a 16px row at a quarter.
            {
              const white = new Float64Array(INST);
              setRect(white, 0, 0, 0, 8, 8, 1, 1, 1, 1);
              const ready = H.layerRender(40, 8, 8, 1, white, 1);
              const box = new Float64Array(INST);
              setRect(box, 0, 0, 0, 52 / dpr, 52 / dpr, 1, 1, 1, 1);
              const pic = new Float64Array(INST);
              setLayerImage(pic, 0, 0, 0, 52 / dpr, 52 / dpr, 40, 0, 0, 1, 1);
              box[53] = pic[53] = -30 / dpr;
              const drawWhole = (f) => {
                H.renderDirty(0, 0, -1, -1);
                H.present(f, 1, 0, 0, 0);
                return readFrame();
              };
              const boxPx = drawWhole(box);
              const picPx = drawWhole(pic);
              let picDiff = 0, picWhole = true;
              for (let y = 0; y < 48; y++) {
                for (let x = 2; x < 50; x++) {
                  const a = pxAt(boxPx, cw, x, ch - 1 - y)[0], b = pxAt(picPx, cw, x, ch - 1 - y)[0];
                  picDiff = Math.max(picDiff, Math.abs(a - b));
                  if (y >= 30 && b !== 255) picWhole = false;
                }
              }
              const picLevels = [];
              for (let x = 32; x < 48; x++) picLevels.push(pxAt(picPx, cw, x, ch - 8)[0]);
              const picSum = picLevels.reduce((s, v) => s + v, 0);
              const picErrors = drainHostErr();
              H.layerDestroy(40);
              const picOk = ready === 1 && picErrors.length === 0 && picDiff === 0 && picWhole &&
                Math.min(...picLevels) >= 65 && Math.max(...picLevels) <= 68 &&
                Math.min(...picLevels) < Math.max(...picLevels) && Math.abs(picSum * 256 - 255 * 67 * 16) <= 2 * 256;
              if (picOk) hostPassed++;
              hostChecks.push({ name: 'host:smooth_fades_picture', ok: picOk, picDiff, picWhole, picLevels, picSum,
                                glErrors: picErrors });
            }

            // Keep a glyph run intact across a rounded intersection and an exclusion on a partial frame.
            const glyphs = new Float64Array(4 * INST);
            const atlasReady = H.atlasPut(0, 0, 1, 1, new Uint8Array([255]));
            for (let i = 0; i < 4; i++) {
              const x = 4 + i * 14;
              setRect(glyphs, i, x / dpr, 6 / dpr, 12 / dpr, 12 / dpr, 1, 1, 1, 1);
              glyphs[i * INST + 5] = 1;
              glyphs.set([0, 0, 1, 1], i * INST + 12);
            }
            glyphs[3 * INST + 5] = 11; // plain icon following the mixed glyph run
            const drawGlyphs = (whole) => {
              H.renderDirty(18 / dpr, 6 / dpr, whole ? -1 : 40 / dpr, whole ? -1 : 12 / dpr);
              H.present(glyphs, 4, 0, 0, 0);
              return readFrame();
            };
            const uncut = drawGlyphs(false); // retained baseline after the whole fade frame
            glyphs.set([18 / dpr, 6 / dpr, 30 / dpr, 18 / dpr], INST + 16);
            glyphs.set([18 / dpr, 6 / dpr, 30 / dpr, 18 / dpr], INST + 60);
            glyphs.fill(6 / dpr, INST + 24, INST + 28);
            glyphs.set([32 / dpr, 6 / dpr, 44 / dpr, 18 / dpr], 2 * INST + 40);
            glyphs.fill(-6 / dpr, 2 * INST + 44, 2 * INST + 48);
            hgl.scissor(0, 0, cw, ch);
            glyphs[3 * INST + 8] = 0; // white to cyan
            const clipped = drawGlyphs(false);
            const clipScissor = Array.from(hgl.getParameter(hgl.SCISSOR_BOX));
            const full = drawGlyphs(true);
            const clipErrors = drainHostErr();
            const red = (buf, x, y) => buf[((ch - 1 - y) * cw + x) * 4];
            const identical = clipped.every((v, i) => v === full[i]);
            const clipOk = atlasReady && !clipErrors.length && identical && clipScissor[2] > 0 && clipScissor[2] < cw &&
              red(uncut, 18, 6) === 255 && red(uncut, 38, 12) === 255 && red(clipped, 10, 12) === 255 &&
              red(clipped, 18, 6) < 255 && red(clipped, 24, 12) === 255 && red(clipped, 38, 12) === 0 &&
              red(uncut, 52, 12) === 255 && nearRgba(pxAt(clipped, cw, 52, ch - 13), [0, 255, 255, 255], 0);
            if (clipOk) hostPassed++;
            hostChecks.push({ name: 'host:glyph_clips_partial', ok: clipOk, identical, scissor: clipScissor, glErrors: clipErrors });

            // A nested list shifted up eight physical pixels. The red row must
            // move by blit and the green row must enter in the exposed strip.
            const rows = new Float32Array(2 * INST);
            setRect(rows, 0, 0, 20 / dpr, 40 / dpr, 12 / dpr, 1, 0, 0, 1);
            setRect(rows, 1, 0, lph, 40 / dpr, 8 / dpr, 0, 1, 0, 1);
            H.groupSet(71, rows, [0, 0], 2);
            const list = new Float32Array(2 * INST);
            list[0] = 4 / dpr; list[5] = 13;
            list.set([71, 0, 2], 12);
            H.groupSet(72, list, [0], 1);
            list[0] = 0; list[12] = 72;
            list.set([8 / dpr, 0, 36 / dpr, lph], 16);
            H.renderDirty(0, 0, -1, -1);
            H.present(list, 2, 0, 0, 0);
            H.renderDirty(0, 0, 1, 1);
            H.present(list, 2, 0, 0, 0);
            list[1] = -8 / dpr;
            hgl.scissor(0, 0, cw, ch);
            H.renderScrollShift(0, 0, lpw, lph, 0, -8);
            H.renderDirty(0, lph - 8 / dpr, lpw, 8 / dpr);
            H.present(list, 2, 0, 0, 0);
            const shifted = readFrame();
            const strip = Array.from(hgl.getParameter(hgl.SCISSOR_BOX));
            H.groupSet(71, null, null, 0);
            H.groupSet(72, null, null, 0);
            for (const b of [0, INST]) {
              rows[b] += 4 / dpr; rows[b + 1] -= 8 / dpr;
              rows.set(list.subarray(16, 20), b + 16);
            }
            H.renderDirty(0, 0, -1, -1);
            H.present(rows, 2, 0, 0, 0);
            const reference = readFrame(), groupErrors = drainHostErr();
            let groupDiff = 0;
            for (let i = 0; i < shifted.length; i += 4) {
              if (shifted[i] !== reference[i] || shifted[i + 1] !== reference[i + 1] ||
                  shifted[i + 2] !== reference[i + 2] || shifted[i + 3] !== reference[i + 3]) groupDiff++;
            }
            const groupOk = groupDiff === 0 && !groupErrors.length && strip[3] > 0 && strip[3] < ch &&
              red(shifted, 12, 15) === 255 && red(shifted, 6, 15) === 0 && pxAt(shifted, cw, 12, 3)[1] === 255;
            if (groupOk) hostPassed++;
            hostChecks.push({ name: 'host:retained_group_scroll', ok: groupOk, cw, ch, groupDiff, strip, glErrors: groupErrors });
          } finally {
            if (prevMbRender === undefined) delete globalThis.__mbrender;
            else globalThis.__mbrender = prevMbRender;
          }
        }

        // Compare overlapping partial repaints against a forced cold full draw.
        // Changing the shadow first overwrites the one shared pyramid.
        for (const scale of [1, 2, 3]) {
          const prevMbRender = globalThis.__mbrender;
          const oldDpr = Object.getOwnPropertyDescriptor(window, 'devicePixelRatio');
          const draw = hgl.drawArrays, scissor = hgl.scissor;
          let passes = 0, partial = false;
          try {
            // readPixels below needs a synchronous present even on software WebGL.
            globalThis.__mbrender = true;
            Object.defineProperty(window, 'devicePixelRatio', { configurable: true, value: scale });
            H.requestFrame();
            await new Promise(resolve => requestAnimationFrame(resolve));
            const w = hostCanvas.width, h = hostCanvas.height;
            if (scale === 3) {
              // An odd-sized transparent checker magnified across the 32pt precision boundary.
              const src = new Float32Array(17 * INST);
              for (let i = 0; i < 17; i++) {
                setRect(src, i, 0, i * 2, 23, 1, 1, 1, 1, 1);
              }
              const ready = H.layerRender(61, 23, 33, 1, src, 17);
              for (const blur of [false, true]) {
                const frames = [];
                const read = () => {
                  hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
                  const pixels = new Uint32Array(w * h);
                  hgl.readPixels(0, 0, w, h, hgl.RGBA, hgl.UNSIGNED_BYTE, new Uint8Array(pixels.buffer));
                  return pixels;
                };
                const scene = dy => {
                  const a = new Float32Array((blur ? 4 : 1) * INST);
                  const y = (63 + dy) / scale;
                  if (!blur) {
                    setLayerImage(a, 0, 5, y, 54, 37, 61, 0, 0, 1, 1);
                  } else {
                    setRect(a, 0, 18, y, 28, 21, 0, 0, 0, 0);
                    a[5] = 14; a[7] = 2;
                    setRect(a, 1, 18, y, 28, 21, 1, 0, 0, 1);
                    a.fill(6, INST + 36, INST + 40);
                    setLayerImage(a, 2, 20, y + 2, 23, 17, 61, 0, 0, 1, 1);
                    setRect(a, 3, 18, y, 28, 21, 1, 1, 1, 1);
                    a[3 * INST + 5] = 15;
                  }
                  return a;
                };
                const present = a => H.present(a, a.length / INST, 0, 0, 0);
                for (const dy of [-22, 22]) {
                  const a = scene(0), b = scene(dy);
                  H.renderDirty(0, 0, -1, -1);
                  present(a);
                  H.renderDirty(0, 0, 1, 1);
                  present(a);
                  const old = read();
                  hgl.scissor(0, 0, w, h);
                  H.renderScrollShift(0, 0, 64, 64, 0, dy);
                  H.renderDirty(0, dy < 0 ? (h + dy) / scale : 0, 64, Math.abs(dy) / scale);
                  present(b);
                  const moved = read();
                  const strip = Array.from(hgl.getParameter(hgl.SCISSOR_BOX));
                  H.renderDirty(0, 0, -1, -1);
                  present(b);
                  const cold = read();
                  let diff = 0, changed = 0, overlapDiff = 0;
                  for (let i = 0; i < cold.length; i++) {
                    if (moved[i] !== cold[i]) diff++;
                    if (old[i] !== cold[i]) changed++;
                    const j = i + dy * w; // readPixels starts at the bottom.
                    if (j >= 0 && j < old.length && old[j] !== cold[i]) overlapDiff++;
                  }
                  frames.push({ dy, diff, changed, overlapDiff, strip });
                }
                const glErrors = drainHostErr();
                const ok = !!ready && w === 192 && h === 192 && !glErrors.length &&
                  frames.every(f => f.changed > 0 && !f.diff && !f.overlapDiff && f.strip[3] < h);
                if (ok) hostPassed++;
                hostChecks.push({ name: blur ? 'host:blur_shift_3x' : 'host:scaled_picture_shift_3x',
                  ok, w, h, ready, frames, glErrors });
              }
              H.layerDestroy(61);
              continue;
            }
            // A settling box at the top must not widen the scrollbar on the bottom glass.
            {
              const scene = new Float64Array(4 * INST);
              setRect(scene, 0, 0, 0, 32, 64, 0.2, 0.4, 0.8, 1);
              for (const i of [1, 2]) {
                setRect(scene, i, 8, i === 1 ? 4 : 44, 48, 16, 1, 1, 1, 0.2);
                scene[i * INST + 5] = 5;
                scene[i * INST + 7] = -2;
                scene[i * INST + 20] = -i;
              }
              setRect(scene, 3, 45, 46, 7, 10, 1, 0, 0, 1);
              const state = H.glassState();
              const frames = [];
              const full = () => {
                H.renderDirty(0, 0, -1, -1);
                H.present(scene, 4, 0, 0, 0);
              };
              const read = () => {
                const pixels = new Uint8Array(w * h * 4);
                hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
                hgl.readPixels(0, 0, w, h, hgl.RGBA, hgl.UNSIGNED_BYTE, pixels);
                return pixels;
              };
              full();
              H.renderDirty(45, 46, 7, 10);
              H.present(scene, 4, 0, 0, 0);
              for (const source of ['ad', 'veil']) {
                const slot = source === 'ad' ? state.adSlots[0] : state.veil.slots[0];
                const saved = { ...slot };
                const cuts = [], hits = new Set();
                hgl.scissor = function(...rect) {
                  cuts.push(rect);
                  for (const id of state.damageHits.keys()) hits.add(id);
                  return scissor.apply(this, rect);
                };
                Object.assign(slot, source === 'ad' ? { active: true } : { who: 1 },
                  { cx: 24, cy: 12, hx: 2, hy: 2, settleLeft: 0.09 });
                state.setSettling(true);
                scene[3 * INST + 9] = source === 'ad' ? 1 : 0;
                H.renderDirty(45, 46, 7, 10);
                H.present(scene, 4, 0, 0, 0);
                hgl.scissor = scissor;
                const hot = read();
                Object.assign(slot, saved);
                state.setSettling(false);
                state.slotsInvalidate();
                full();
                const cold = read();
                let diff = 0;
                for (let k = 0; k < hot.length; k += 4)
                  if (hot[k] !== cold[k] || hot[k + 1] !== cold[k + 1] || hot[k + 2] !== cold[k + 2] || hot[k + 3] !== cold[k + 3]) diff++;
                const narrow = cuts.some(([x, y, cw, ch]) => x === 45 * scale - 1 && y === 8 * scale - 1 &&
                  cw === 7 * scale + 2 && ch === 10 * scale + 2);
                const expanded = cuts.some(([x, y, cw, ch]) => x <= 8 * scale && y <= 44 * scale &&
                  x + cw >= 56 * scale && y + ch >= 60 * scale);
                frames.push({ source, cuts, hits: [...hits], narrow, expanded, diff });
              }
              const glErrors = drainHostErr();
              const ok = !glErrors.length && frames.every(f => !f.diff && f.narrow && f.expanded && f.hits.length === 1 && f.hits[0] === 2);
              if (ok) hostPassed++;
              hostChecks.push({ name: 'host:glass_settling_' + scale + 'x', ok, frames, glErrors });
            }
            const buf = new Float64Array(5 * INST);
            setRect(buf, 0, 12, 12, 40, 40, 0, 0, 0, 1);
            buf[5] = 14; buf[7] = 18;
            setRect(buf, 1, 12, 12, 40, 40, 0, 0, 1, 0.8);
            buf[INST + 5] = 2; buf[INST + 7] = 4;
            setRect(buf, 2, 16, 16, 32, 32, 1, 0, 0, 1);
            buf[3 * INST + 5] = 15; buf[3 * INST + 11] = 1;
            buf[3 * INST + 18] = buf[3 * INST + 19] = 64;
            setRect(buf, 4, 24, 24, 16, 16, 0, 1, 0, 0.5);
            hgl.drawArrays = function(...args) { passes++; return draw.apply(this, args); };
            hgl.scissor = function(x, y, sw, sh) {
              if (sw > 0 && sh > 0 && sw < w && sh < h) partial = true;
              return scissor.call(this, x, y, sw, sh);
            };
            function paint(part) {
              passes = 0; partial = false;
              if (part) H.renderDirty(22, 22, 20, 20);
              else H.renderDirty(0, 0, -1, -1);
              H.present(buf, 5, 0, 0, 0);
              const pixels = new Uint8Array(w * h * 4);
              hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
              hgl.readPixels(0, 0, w, h, hgl.RGBA, hgl.UNSIGNED_BYTE, pixels);
              return pixels;
            }
            paint(false); // replace the previous scene outside the button too
            const first = paint(true);
            const frames = [];
            for (const green of [0.2, 0.6]) {
              buf[4 * INST + 9] = green;
              const hot = paint(true), hotPasses = passes, cut = partial;
              buf[INST + 10] = 0;
              paint(false);
              buf[INST + 10] = 1;
              const cold = paint(false);
              let diff = 0;
              for (let i = 0; i < hot.length; i += 4)
                if (hot[i] !== cold[i] || hot[i + 1] !== cold[i + 1] || hot[i + 2] !== cold[i + 2] || hot[i + 3] !== cold[i + 3]) diff++;
              const center = (h / 2 * w + w / 2) * 4;
              frames.push({ diff, hotPasses, coldPasses: passes, cut,
                painted: hot[center] > 0 && hot[center + 1] !== first[center + 1] });
            }
            const glErrors = drainHostErr();
            const ok = w === 64 * scale && h === w && !glErrors.length &&
              frames.every(f => f.cut && f.painted && !f.diff && !f.hotPasses && f.coldPasses === 5);
            if (ok) hostPassed++;
            hostChecks.push({ name: 'host:plain_blur_reuse_' + scale + 'x', ok, w, h, frames, glErrors });
          } finally {
            if (prevMbRender === undefined) delete globalThis.__mbrender;
            else globalThis.__mbrender = prevMbRender;
            hgl.drawArrays = draw; hgl.scissor = scissor;
            if (oldDpr) Object.defineProperty(window, 'devicePixelRatio', oldDpr);
            else delete window.devicePixelRatio;
          }
        }
        // Shrunk two-page WebGL2 atlas parity: force 4096..512 OOM so host shrinks to 256, grow to 2 pages,
        // upload two distinct 16x16 coverage masks (page 0 left-half blue, page 1 right-half red), and assert
        // page 1 renders distinct red pixels matching between cold full frame and partial dirty redraw.
        {
          const origTex3D = hgl.texStorage3D.bind(hgl);
          const origGetErr = hgl.getError.bind(hgl);
          const fakeErrs = [];
          const attempts = [];
          let glErrors = [];
          let ok = false;
          let detail = {};
          try {
            hgl.texStorage3D = (target, levels, fmt, w, h, d) => {
              if (target === hgl.TEXTURE_2D_ARRAY) {
                attempts.push([w, h, d]);
                if (w >= 512) { fakeErrs.push(hgl.OUT_OF_MEMORY); return; }
              }
              return origTex3D(target, levels, fmt, w, h, d);
            };
            hgl.getError = () => fakeErrs.length ? fakeErrs.shift() : origGetErr();
            H.renderInit(64, 64, 1);
            const side = H.atlasSize(false);
            const grew = H.atlasPages(false, 2);
            const m0 = new Uint8Array(16 * 16);
            const m1 = new Uint8Array(16 * 16);
            for (let y = 0; y < 16; y++) {
              for (let x = 0; x < 16; x++) {
                m0[y * 16 + x] = x < 8 ? 255 : 0;
                m1[y * 16 + x] = x >= 8 ? 255 : 0;
              }
            }
            const put0 = H.atlasPut(4, 4, 16, 16, m0);
            const put1 = H.atlasPut(4, side + 4, 16, 16, m1);
            const mkGlyph = (x, y, ax, ay, r, g, b) => {
              const v = new Float64Array(INST);
              v[0] = x; v[1] = y; v[2] = 16; v[3] = 16; v[5] = 1;
              v[8] = r; v[9] = g; v[10] = b; v[11] = 1;
              v[12] = ax; v[13] = ay; v[14] = 16; v[15] = 16;
              v[16] = -1e9; v[17] = -1e9; v[18] = 1e9; v[19] = 1e9;
              return v;
            };
            const buf = new Float64Array(3 * INST);
            setRect(buf, 0, 0, 0, 64, 64, 1, 1, 1, 1);
            buf.set(mkGlyph(8, 8, 4, 4, 0.05, 0.15, 0.95), INST);
            buf.set(mkGlyph(40, 8, 4, side + 4, 0.95, 0.1, 0.05), 2 * INST);
            H.renderDirty(0, 0, -1, -1);
            H.present(buf, 3, 0, 0, 0);
            const cold = H.renderPixels().px;
            const blocker = new Float64Array(4 * INST);
            blocker.set(buf, 0);
            setRect(blocker, 3, 36, 4, 24, 24, 0.1, 0.8, 0.1, 1);
            H.renderDirty(36, 4, 24, 24);
            H.present(blocker, 4, 0, 0, 0);
            const blocked = H.renderPixels().px;
            hgl.scissor(0, 0, 64, 64);
            H.renderDirty(36, 4, 24, 24);
            H.present(buf, 3, 0, 0, 0);
            const partialScissor = Array.from(hgl.getParameter(hgl.SCISSOR_BOX));
            const partial = H.renderPixels().px;
            let page0LeftBlue = 0, page0RightBlue = 0, page1LeftRed = 0, page1RightRed = 0, maskDiff = 0;
            let diffPixels = 0, blockedDiff = 0;
            for (let y = 0; y < 16; y++) {
              for (let x = 0; x < 16; x++) {
                const i0 = ((8 + y) * 64 + (8 + x)) * 4;
                const i1 = ((8 + y) * 64 + (40 + x)) * 4;
                const ink0 = cold[i0 + 2] - cold[i0] > 80;
                const ink1 = cold[i1] - cold[i1 + 2] > 80;
                if (ink0) { if (x < 8) page0LeftBlue++; else page0RightBlue++; }
                if (ink1) { if (x < 8) page1LeftRed++; else page1RightRed++; }
                if (ink0 !== ink1) maskDiff++;
              }
            }
            for (let i = 0; i < cold.length; i += 4) {
              if (cold[i] !== partial[i] || cold[i + 1] !== partial[i + 1] || cold[i + 2] !== partial[i + 2] || cold[i + 3] !== partial[i + 3]) diffPixels++;
              if (Math.max(Math.abs(cold[i] - blocked[i]), Math.abs(cold[i + 1] - blocked[i + 1]), Math.abs(cold[i + 2] - blocked[i + 2])) > 20) blockedDiff++;
            }
            glErrors = drainHostErr();
            const partialScissorOk = partialScissor[0] > 0 && partialScissor[1] > 0 &&
              partialScissor[2] > 0 && partialScissor[2] < 64 &&
              partialScissor[3] > 0 && partialScissor[3] < 64;
            const attemptsOk = attempts.length >= 2 &&
              JSON.stringify(attempts.slice(-2)) === JSON.stringify([[256,256,1],[256,256,2]]) &&
              attempts.slice(0, -2).every(([w, h, d]) => w >= 512 && w === h && d === 1);
            ok = side === 256 && grew && H.atlasPagesNow(false) === 2 && put0 && put1 &&
              attemptsOk && partialScissorOk &&
              page0LeftBlue >= 100 && page0RightBlue === 0 && page1LeftRed === 0 && page1RightRed >= 100 &&
              maskDiff >= 200 && blockedDiff >= 100 && diffPixels === 0 && glErrors.length === 0;
            detail = { side, grew, put0, put1, attempts, partialScissor, page0LeftBlue, page0RightBlue, page1LeftRed, page1RightRed, maskDiff, blockedDiff, diffPixels, glErrors };
          } finally {
            hgl.texStorage3D = origTex3D;
            hgl.getError = origGetErr;
          }
          if (ok) hostPassed++;
          hostChecks.push({ name: 'host:atlas_shrink_pages', ok, ...detail });
        }

        // host:progressive_blur_easing — pure-blur striped hot-vs-cold cache isolation + white-veil midpoint weights.
        {
          const prevMbRender = globalThis.__mbrender;
          globalThis.__mbrender = true;
          try {
            const state = H.glassState();
            const Wp = 64, Hp = 64, Sp = 2;
            const pw = Wp * Sp, ph = Hp * Sp;
            H.renderInit(Wp, Hp, Sp);
            const readPx = () => {
              const out = new Uint8Array(pw * ph * 4);
              hgl.bindFramebuffer(hgl.FRAMEBUFFER, null);
              hgl.readPixels(0, 0, pw, ph, hgl.RGBA, hgl.UNSIGNED_BYTE, out);
              return out;
            };
            const packPair = (a, b) => Math.round(Math.max(0, Math.min(1, a)) * 2047) * 2048 + Math.round(Math.max(0, Math.min(1, b)) * 2047);
            const pushProg = (buf, idx, blur, sat, r, g, b, a, tid, cb) => {
              const o = idx * INST;
              buf[o + 0] = 0; buf[o + 1] = 0; buf[o + 2] = Wp; buf[o + 3] = Hp;
              buf[o + 4] = 0; buf[o + 5] = 5; buf[o + 6] = sat; buf[o + 7] = blur;
              buf[o + 8] = r; buf[o + 9] = g; buf[o + 10] = b; buf[o + 11] = a;
              buf[o + 15] = 1;
              buf[o + 16] = 0; buf[o + 17] = 0; buf[o + 18] = Wp; buf[o + 19] = Hp;
              buf[o + 20] = tid;
              buf[o + 21] = cb ? packPair(cb[0], cb[1]) : 0;
              buf[o + 22] = cb ? -2.0 : -1.0;
              buf[o + 23] = cb ? packPair(cb[2], cb[3]) : 0;
              buf[o + 54] = Hp; buf[o + 55] = Hp;
            };
            const stripes = new Float64Array(10 * INST);
            setRect(stripes, 0, 0, 0, Wp, Hp, 1, 1, 1, 1);
            for (let s = 0; s < 8; s++) {
              const odd = s % 2 === 1;
              setRect(stripes, 1 + s, 0, s * 8, Wp, 4, odd ? 0.95 : 0.05, odd ? 0.2 : 0.1, odd ? 0.1 : 0.95, 1);
            }
            // 1) Cold Soft
            pushProg(stripes, 9, 16, 1.0, 0, 0, 0, 0, -820, null);
            state.slotsInvalidate();
            H.renderDirty(0, 0, -1, -1);
            H.present(stripes, 10, 0, 0, 0);
            const pxSoft = readPx();
            // 2) Hot EaseOut (NO slotsInvalidate -> verifies grabSame compares easing params)
            pushProg(stripes, 9, 16, 1.0, 0, 0, 0, 0, -820, [0, 0, 0.58, 1.0]);
            H.renderDirty(0, 0, -1, -1);
            H.present(stripes, 10, 0, 0, 0);
            const pxHot = readPx();
            // 3) Cold EaseOut
            state.slotsInvalidate();
            H.renderDirty(0, 0, -1, -1);
            H.present(stripes, 10, 0, 0, 0);
            const pxCold = readPx();
            let maxHotDiff = 0, softVsEoutPx = 0;
            for (let i = 0; i < pw * ph * 4; i += 4) {
              for (let c = 0; c < 3; c++) {
                const d = Math.abs(pxHot[i + c] - pxCold[i + c]);
                if (d > maxHotDiff) maxHotDiff = d;
              }
              if (Math.abs(pxSoft[i] - pxCold[i]) > 2 || Math.abs(pxSoft[i + 1] - pxCold[i + 1]) > 2 || Math.abs(pxSoft[i + 2] - pxCold[i + 2]) > 2) {
                softVsEoutPx++;
              }
            }
            // 4) Single-coord hot cache mutation kill (pre-warm Linear, flip one coord at a time)
            const linCb = [0, 0, 1, 1];
            pushProg(stripes, 9, 16, 1.0, 0, 0, 0, 0, -820, linCb);
            state.slotsInvalidate();
            H.renderDirty(0, 0, -1, -1);
            H.present(stripes, 10, 0, 0, 0);
            const pxLin = readPx();
            let singleCoordOk = true;
            const singleCbs = [
              [1, 0, 1, 1],
              [0, 1, 1, 1],
              [0, 0, 0, 1],
              [0, 0, 1, 0],
            ];
            for (const cb of singleCbs) {
              pushProg(stripes, 9, 16, 1.0, 0, 0, 0, 0, -820, linCb);
              state.slotsInvalidate();
              H.renderDirty(0, 0, -1, -1);
              H.present(stripes, 10, 0, 0, 0);
              pushProg(stripes, 9, 16, 1.0, 0, 0, 0, 0, -820, cb);
              H.renderDirty(0, 0, -1, -1);
              H.present(stripes, 10, 0, 0, 0);
              const hPx = readPx();
              state.slotsInvalidate();
              H.renderDirty(0, 0, -1, -1);
              H.present(stripes, 10, 0, 0, 0);
              const cPx = readPx();
              let md = 0, linDiffPx = 0;
              for (let i = 0; i < pw * ph * 4; i += 4) {
                for (let c = 0; c < 3; c++) {
                  const d = Math.abs(hPx[i + c] - cPx[i + c]);
                  if (d > md) md = d;
                }
                if (Math.abs(pxLin[i] - cPx[i]) > 2 || Math.abs(pxLin[i + 1] - cPx[i + 1]) > 2 || Math.abs(pxLin[i + 2] - cPx[i + 2]) > 2) {
                  linDiffPx++;
                }
              }
              if (md > 1 || linDiffPx <= 200) singleCoordOk = false;
            }
            // 5) White-veil midpoint weight check over black background
            const veil = new Float64Array(2 * INST);
            setRect(veil, 0, 0, 0, Wp, Hp, 0, 0, 0, 1);
            const midIdx = 4 * ((ph / 2) * pw + (pw / 2));
            pushProg(veil, 1, 16, 1.0, 1, 1, 1, 1, -821, null);
            state.slotsInvalidate();
            H.renderDirty(0, 0, -1, -1);
            H.present(veil, 2, 0, 0, 0);
            const rSoft = readPx()[midIdx];
            pushProg(veil, 1, 16, 1.0, 1, 1, 1, 1, -821, [0, 0, 0.58, 1.0]);
            state.slotsInvalidate();
            H.renderDirty(0, 0, -1, -1);
            H.present(veil, 2, 0, 0, 0);
            const rEout = readPx()[midIdx];
            const glErrors = drainHostErr();
            const ok = maxHotDiff <= 1 && softVsEoutPx > 200 && singleCoordOk && rEout + 30 < rSoft &&
              Math.abs(rSoft - 134) <= 8 && Math.abs(rEout - 80) <= 8 && glErrors.length === 0;
            if (ok) hostPassed++;
            hostChecks.push({ name: 'host:progressive_blur_easing', ok, maxHotDiff, softVsEoutPx, singleCoordOk, rSoft, rEout, glErrors });
          } finally {
            if (prevMbRender === undefined) delete globalThis.__mbrender;
            else globalThis.__mbrender = prevMbRender;
          }
        }
      }
    } catch (err) {
      if ((err && err.isContextLost) || (hostTracker && hostTracker.isLost())) {
        return hostTracker.report({ hostChecks, hostPassed });
      }
      hostChecks.push({ name: 'host:exception', ok: false, error: String(err && err.stack || err) });
    }
    if (hostTracker && hostTracker.isLost()) {
      return hostTracker.report({ hostChecks, hostPassed });
    }
    if (hostTracker && hgl && rawHostReadPixels && hostPassed !== hostChecks.length) {
      const probe = probeGpuReadbackAlive(hgl, rawHostReadPixels);
      if (!probe.alive) {
        hostTracker.markLost('silent-gpu-dead:host:rgba=' + probe.rgba.join(',') + ':err=' + probe.glError);
        return hostTracker.report({ hostChecks, hostPassed });
      }
    }

    return { hostChecks, hostPassed };
  }
  await post(report);
})();
</script>
</body>
</html>`;
}

async function runCheck() {
  const chromeBin = findChromeBinary();
  const shaders = extractShaders(HOST_JS_PATH);
  const programs = buildTestPrograms(shaders);
  // 8-texel atlas variants: colour glyph multi-page check (kind 3) and non-adaptive icon parity (kind 1 vs kind 11)
  const small = extractShaders(HOST_JS_PATH, 8);
  const smallFsTail = small.FS.slice('#version 300 es\n'.length);
  programs.push(
    {
      name: 'FS(ONE_KIND=3,ATLAS=8)',
      vs: small.VS,
      fs: `#version 300 es\n#define ONE_KIND 3\n${smallFsTail}`,
    },
    {
      name: 'FS(ONE_KIND=1,ATLAS=8)',
      vs: small.VS,
      fs: `#version 300 es\n#define ONE_KIND 1\n${smallFsTail}`,
    },
    {
      name: 'FS(ONE_KIND=1,PLAIN,ATLAS=8)',
      vs: small.VS,
      fs: `#version 300 es\n#define ONE_KIND 1\n#define MB_PLAIN_CLIP 1\n${smallFsTail}`,
    },
  );
  for (const kind of [7, 11]) {
    programs.push({
      name: `FS(ONE_KIND=${kind},ATLAS=8)`,
      vs: small.vertexFor(kind),
      fs: `#version 300 es\n#define ONE_KIND ${kind}\n${smallFsTail}`,
    });
  }
  for (const kind of [0, 2, 6, 7, 10, 11, 13, 20]) {
    const name = `FS(ONE_KIND=${kind}${kind === 7 || kind === 11 ? ',ATLAS=8' : ''})`;
    const fixed = programs.find((item) => item.name === name);
    programs.push({ name: name + ' dynamic VS', vs: shaders.VS_AD, fs: fixed.fs });
    if ([0, 2, 7, 11, 20].includes(kind)) {
      const host = kind === 7 || kind === 11 ? small : shaders;
      programs.push({ name: name + ' short clip', vs: host.vertexFor(kind), fs: host.fragmentSource(kind, true) });
    }
  }
  const addCompact = (kind, short) => {
    const host = kind === 7 || kind === 11 ? small : shaders;
    const name = 'FS(ONE_KIND=' + kind + (host === small ? ',ATLAS=8)' : ')') + (short ? ' short clip' : '');
    const fs = host.fragmentSource(kind, short, true);
    if (!fs.includes('#define MB_COMPACT 1\n')) throw new Error('Missing compact fragment for ' + name);
    programs.push({ name: name + ' compact', vs: host.vertexFor(kind), fs });
  };
  for (const kind of [-1, 0, 6, 13, 20, 21]) addCompact(kind, false);
  for (const kind of [0, 2, 7, 11, 20]) addCompact(kind, true);
  const html = buildHtmlPage(programs);
  // Instrument only the served fixture. Observe the pinned hits while drawing each scissor.
  const hostJsSrc = fs.readFileSync(HOST_JS_PATH, 'utf8')
    .replace('H.renderGrabOf =', `H.glassState = () => ({
      adSlots, veil, damageHits, slotsInvalidate, setSettling(v) { adSettling = v; }
    }); H.renderGrabOf =`);
  const hostWebgpuJsSrc = fs.readFileSync(HOST_WEBGPU_JS_PATH, 'utf8');

  // One overall budget across attempts; retries only for a browser that never asked for the page, died before
  // answering (headless Chromium's network service can crash at start and then never load the URL), or reported
  // WebGL2 context loss. A normal report, passing or failing, is never retried.
  const timeoutMs = Number(process.env.WEB_SHADER_TIMEOUT_MS || 60000);
  const startupMs = Number(process.env.WEB_SHADER_STARTUP_TIMEOUT_MS || 15000);
  const rawMaxAttempts = process.env.WEB_SHADER_MAX_ATTEMPTS;
  const maxAttempts = rawMaxAttempts === undefined || rawMaxAttempts === ''
    ? (process.platform === 'darwin' ? 3 : 2)
    : Number(rawMaxAttempts);
  if (!Number.isInteger(maxAttempts) || maxAttempts < 1) {
    throw new Error(`WEB_SHADER_MAX_ATTEMPTS must be a positive integer (>= 1), got: ${rawMaxAttempts}`);
  }
  const rawRetryDelayMs = process.env.WEB_SHADER_RETRY_DELAY_MS;
  const retryDelayMs = rawRetryDelayMs === undefined || rawRetryDelayMs === ''
    ? (process.platform === 'darwin' ? 1500 : 0)
    : Number(rawRetryDelayMs);
  if (!Number.isFinite(retryDelayMs) || retryDelayMs < 0) {
    throw new Error(`WEB_SHADER_RETRY_DELAY_MS must be a non-negative number (>= 0), got: ${rawRetryDelayMs}`);
  }
  const deadline = performance.now() + timeoutMs;
  const active = new Map();
  const tasks = new Map();
  const liveChildren = new Set();
  const closingWaiters = new Set();
  let closing = false;
  const wakeClosingWaiters = () => {
    for (const wake of closingWaiters) wake();
    closingWaiters.clear();
  };
  const sleepUntilClosing = (ms) => new Promise((resolve) => {
    if (closing || ms <= 0) { resolve(); return; }
    const done = () => {
      clearTimeout(timer);
      closingWaiters.delete(done);
      resolve();
    };
    const timer = setTimeout(done, ms);
    closingWaiters.add(done);
  });
  let attempts = 0; // Maximum attempts across workers, not the total number of launches.
  // A worker's successful report survives another worker's browser crash.
  // Start workers on page demand so a failed startup launches nothing else.
  async function runPart(part) {
    for (let attempt = 1; ; attempt++) {
      if (closing) throw new Error('Shader check ended');
      attempts = Math.max(attempts, attempt);
      try {
        return await runCheckOnce({ chromeBin, port, active, liveChildren, part, attempt, startupMs, timeoutMs: deadline - performance.now() });
      } catch (err) {
        const left = deadline - performance.now();
        if (closing || !err.browserRetryable || attempt >= maxAttempts || left <= 0) throw err;
        const delayMs = Math.min(retryDelayMs, Math.max(0, left - 1000));
        console.error(`WebGL2 Shader Gate (${part}): browser attempt ${attempt} failed before answering, retrying${delayMs > 0 ? ` in ${Math.round(delayMs)}ms` : ''} (${Math.round(left / 1000)}s left): ${String(err.message).split('\n')[0]}`);
        if (delayMs > 0 && !closing) await sleepUntilClosing(delayMs);
        if (closing) throw new Error('Shader check ended');
      }
    }
  }

  const server = http.createServer((req, res) => {
    const { pathname: reqPath, searchParams } = new URL(req.url, 'http://127.0.0.1');
    const part = searchParams.get('part') || 'main';
    const worker = active.get(part);
    if (req.method === 'GET' && (reqPath === '/' || reqPath === '/index.html') && worker) {
      worker.pageRequested = true;
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(html);
      return;
    }
    const delegated = req.method === 'GET' && /^\/(compact|liquid|host)-check$/.exec(reqPath);
    if (delegated) {
      if (closing) {
        res.writeHead(503).end();
        return;
      }
      const key = delegated[1];
      if (!tasks.has(key)) tasks.set(key, runPart(key));
      tasks.get(key).then(report => res.end(JSON.stringify(report)), err => {
        active.get('main')?.reject(new Error(key + ': ' + err.message));
        res.destroy();
      });
      return;
    }
    if (req.method === 'GET' && reqPath === '/host.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostJsSrc);
      return;
    }
    if (req.method === 'GET' && reqPath === '/host_webgpu.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostWebgpuJsSrc);
      return;
    }
    if (req.method === 'POST' && reqPath === '/result' && worker &&
        (!searchParams.has('attempt') || Number(searchParams.get('attempt')) === worker.attempt)) {
      const chunks = [];
      req.on('data', c => chunks.push(c));
      req.on('end', () => {
        res.end('ok');
        try {
          const report = JSON.parse(Buffer.concat(chunks).toString('utf8'));
          if (report && report.contextLost === true) {
            const tail = worker.stderrTail ? worker.stderrTail() : '';
            throw browserFault(`WebGL2 context lost at ${report.contextLostAt || 'unknown'}.\nBrowser stderr:\n${tail}`);
          }
          if (part !== 'main' && report.error) throw new Error(report.error);
          worker.resolve(report);
        } catch (err) {
          worker.reject(err);
        }
      });
      return;
    }
    res.writeHead(404);
    res.end();
  });

  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  let interrupted;
  const interrupt = (signal) => {
    closing = true;
    wakeClosingWaiters();
    for (const child of liveChildren) killBrowser(child);
    liveChildren.clear();
    interrupted = signal;
    active.get('main')?.reject(new Error(signal));
  };
  process.once('SIGINT', interrupt);
  process.once('SIGTERM', interrupt);
  try {
    const report = await runPart('main');
    report.chromeBin = chromeBin;
    report.browserAttempts = attempts;
    return report;
  } finally {
    closing = true;
    wakeClosingWaiters();
    for (const worker of active.values()) worker.reject(new Error('Shader check ended'));
    server.closeAllConnections?.();
    server.close();
    await Promise.allSettled(tasks.values());
    process.off('SIGINT', interrupt);
    process.off('SIGTERM', interrupt);
    if (interrupted) process.exit(interrupted === 'SIGINT' ? 130 : 143);
  }
}

// Tracks WebGL2 context loss on a canvas/context so readbacks abort instead of cascading all-zero failures.
export function createContextLossTracker(canvas, gl, initialStage = 'unknown') {
  let lost = false;
  let lostAt = '';
  let stage = initialStage;
  const markLost = (where) => {
    if (!lost) {
      lost = true;
      lostAt = where || stage || initialStage || 'unknown';
    }
    return lostAt;
  };
  const isLost = () => {
    if (lost) return true;
    if (gl && typeof gl.isContextLost === 'function' && gl.isContextLost()) {
      markLost(stage);
      return true;
    }
    return false;
  };
  const onContextLost = (e) => {
    if (e && typeof e.preventDefault === 'function') e.preventDefault();
    markLost(stage);
  };
  if (canvas && typeof canvas.addEventListener === 'function') {
    canvas.addEventListener('webglcontextlost', onContextLost);
  }
  return {
    setStage(next) {
      if (next) stage = next;
      return stage;
    },
    getStage() {
      return stage;
    },
    markLost,
    isLost,
    get lostAt() {
      return lostAt;
    },
    assertAlive(where) {
      if (where) stage = where;
      if (isLost()) {
        const at = markLost(where || stage);
        const err = new Error(`WebGL2 context lost at ${at}`);
        err.isContextLost = true;
        err.contextLostAt = at;
        throw err;
      }
    },
    report(extra = {}) {
      const at = markLost(stage);
      return {
        ok: false,
        contextLost: true,
        contextLostAt: at,
        error: `WebGL2 context lost at ${at}`,
        ...extra,
      };
    },
    dispose() {
      if (canvas && typeof canvas.removeEventListener === 'function') {
        canvas.removeEventListener('webglcontextlost', onContextLost);
      }
    },
  };
}

// Probes whether a WebGL2 context that reports isContextLost() === false can still clear and read back pixels.
export function probeGpuReadbackAlive(gl, readPixelsFn) {
  if (!gl) return { alive: false, rgba: [0, 0, 0, 0], glError: 'no-context' };
  if (typeof gl.isContextLost === 'function' && gl.isContextLost()) {
    return { alive: false, rgba: [0, 0, 0, 0], glError: 'context-lost' };
  }
  const read = readPixelsFn || (typeof gl.readPixels === 'function' ? gl.readPixels.bind(gl) : null);
  if (typeof read !== 'function') {
    return { alive: false, rgba: [0, 0, 0, 0], glError: 'no-readPixels' };
  }
  try {
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.disable(gl.SCISSOR_TEST);
    gl.colorMask(true, true, true, true);
    gl.viewport(0, 0, 4, 4);
    gl.clearColor(1, 0, 0, 1);
    gl.clear(gl.COLOR_BUFFER_BIT);
    const px = new Uint8Array(4);
    read(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
    const glError = typeof gl.getError === 'function' ? gl.getError() : 0;
    const rgba = [px[0], px[1], px[2], px[3]];
    const lostAfter = (typeof gl.isContextLost === 'function' && gl.isContextLost()) ||
      (gl.CONTEXT_LOST_WEBGL !== undefined && glError === gl.CONTEXT_LOST_WEBGL);
    const alive = !lostAfter && px[0] >= 250 && px[1] <= 5 && px[2] <= 5 && px[3] >= 250;
    return { alive, rgba, glError };
  } catch (err) {
    return { alive: false, rgba: [0, 0, 0, 0], glError: String((err && err.message) || err) };
  }
}

// (a browser that failed before any report: its start, a crash, or an exit; worth one more launch)
function browserFault(message) {
  const err = new Error(message);
  err.browserRetryable = true;
  return err;
}

function killBrowser(child) {
  if (!Number.isInteger(child.pid) || child.pid <= 1) return;
  if (process.platform !== 'win32') {
    // Each detached browser leads a private process group, including its renderers.
    try {
      process.kill(-child.pid, 'SIGKILL');
      return;
    } catch {}
  }
  try { child.kill('SIGKILL'); } catch {}
}

async function runCheckOnce({ chromeBin, port, active, liveChildren, part, attempt, timeoutMs, startupMs }) {
  const worker = { attempt, pageRequested: false };
  const resultPromise = new Promise((resolve, reject) => {
    worker.resolve = resolve;
    worker.reject = reject;
  });
  active.set(part, worker);
  const rejectResult = worker.reject;
  const url = `http://127.0.0.1:${port}/?INVAR_WEB_BACKEND=webgl2&part=${part}&attempt=${attempt}`;

  const userDataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-shader-check-'));
  const isHeadlessShell = path.basename(chromeBin).includes('headless');
  const args = [
    ...(isHeadlessShell ? [] : ['--headless=new']),
    '--use-gl=angle',
    ...(process.platform === 'darwin' && process.env.INVAR_SWIFTSHADER !== '1'
      ? ['--use-angle=metal']
      // (SwiftShader compiles on the CPU: each program once, for the first draw with it, not every one, drawn or not, as
      // it is linked, and again for that draw)
      : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--disable-angle-features=warmUpPipelineCacheAtLink,supportsGraphicsPipelineLibrary']),
    // Containers often have a tiny /dev/shm, and background networking can stall startup before the page request.
    ...(process.platform === 'linux' ? ['--disable-dev-shm-usage'] : []),
    '--enable-webgl',
    '--ignore-gpu-blocklist',
    '--no-first-run',
    '--no-default-browser-check',
    '--disable-background-networking',
    `--user-data-dir=${userDataDir}`,
    url,
  ];

  const stderrChunks = [];
  const stderrTail = () => Buffer.concat(stderrChunks).toString('utf8').slice(-1000);
  worker.stderrTail = stderrTail;
  const child = spawn(chromeBin, args, {
    detached: process.platform !== 'win32',
    stdio: ['ignore', 'ignore', 'pipe'],
  });
  liveChildren.add(child);
  let stderrText = '';
  child.stderr.on('data', (d) => {
    stderrChunks.push(d);
    if (worker.pageRequested) return;
    stderrText = (stderrText + d.toString('utf8')).slice(-4096);
    if (stderrText.includes('Network service crashed')) {
      rejectResult(browserFault(`Browser network service crashed before loading the page.\nBrowser stderr:\n${stderrTail()}`));
    }
  });
  child.on('error', (err) => rejectResult(browserFault(`Browser failed to start: ${err.message}`)));
  child.on('exit', (code, signal) => {
    if ((code !== null && code !== 0) || signal !== null) {
      rejectResult(browserFault(`Browser exited early (code=${code}, signal=${signal}): ${stderrTail()}`));
    }
  });

  const startup = setTimeout(() => {
    if (!worker.pageRequested) {
      rejectResult(browserFault(`Browser did not request the page within ${startupMs}ms.\nBrowser stderr:\n${stderrTail()}`));
    }
  }, Math.min(startupMs, timeoutMs));
  const timeout = setTimeout(() => {
    const err = new Error(`Timed out waiting for WebGL2 shader check result.\nBrowser stderr:\n${stderrTail()}`);
    rejectResult(worker.pageRequested ? err : browserFault(err.message));
  }, timeoutMs);

  try {
    return await resultPromise;
  } finally {
    clearTimeout(startup);
    clearTimeout(timeout);
    if (liveChildren.delete(child)) killBrowser(child);
    active.delete(part);
    try { fs.rmSync(userDataDir, { recursive: true, force: true }); } catch {}
  }
}

function isDirectMain(argv1, filename) {
  if (!argv1) return false;
  try {
    return fs.realpathSync(argv1) === fs.realpathSync(filename);
  } catch {
    return path.resolve(argv1) === filename;
  }
}

if (isDirectMain(process.argv[1], __filename)) {
runCheck()
  .then((report) => {
    if (JSON_MODE) {
      process.stdout.write(JSON.stringify(report, null, 2) + '\n');
    } else {
      console.log(`WebGL2 Shader Gate (${report.passed}/${report.total} compile/link, ${report.attribPassed || 0}/${report.attribTotal || 0} attrib budget, ${report.drawPassed || 0}/${report.drawTotal || 0} draw/readPixels, ${report.vectorsPassed || 0}/${report.vectorsTotal || 0} V1..V22, ${report.hostPassed || 0}/${report.hostTotal || 0} host E2E) — ${report.ok ? 'PASS' : 'FAIL'}`);
      if (report.renderer) console.log(`  renderer: ${report.renderer}`);
      if (report.version) console.log(`  version : ${report.version}`);
      for (const r of report.results || []) {
        const tag = r.ok ? 'PASS' : 'FAIL';
        console.log(`  [${tag}] ${r.name}`);
        if (!r.ok && r.error) {
          console.log('    ' + r.error.replace(/\n/g, '\n    '));
        }
      }
      for (const a of report.attribChecks || []) {
        if (a.ok) continue;
        console.log(`  [FAIL] ${a.name}: ${a.active} attributes + gl_VertexID ${a.vertexId} + gl_InstanceID ${a.instanceId} = ${a.total} (at most 8), highest location ${a.maxLoc}`);
      }
      for (const d of report.drawChecks || []) {
        const tag = d.ok ? 'PASS' : 'FAIL';
        const extra = d.name.includes('plain clip') ? ` maxDiff=${d.maxDiff}`
          : d.last ? ` maxDiff=${d.maxDiff} first=${JSON.stringify(d.rgba)} last=${JSON.stringify(d.last)}` : d.corner
          ? ` center=${JSON.stringify(d.center)} corner=${JSON.stringify(d.corner)}`
          : d.redCenter
            ? ` blue=${JSON.stringify(d.center)} red=${JSON.stringify(d.redCenter)}`
            : ` center=${JSON.stringify(d.center)}`;
        const errTxt = d.glErrors && d.glErrors.length ? ` glErrors=${JSON.stringify(d.glErrors)}` : '';
        console.log(`  [${tag}] ${d.name}${extra}${errTxt}`);
      }
      for (const v of report.vectors || []) {
        const tag = v.ok ? 'PASS' : 'FAIL';
        console.log(`  [${tag}] ${v.name}: got=(${v.got.join(',')}) expected=${v.expected}`);
      }
      for (const hc of report.hostChecks || []) {
        const tag = hc.ok ? 'PASS' : 'FAIL';
        const detail = !hc.ok || hc.scissor || hc.frames ? ` ${JSON.stringify(hc)}` : hc.error
          ? ` error=${hc.error}`
          : hc.pxLeft
            ? ` pxLeft=${JSON.stringify(hc.pxLeft)} pxRight=${JSON.stringify(hc.pxRight)} pxMul=${JSON.stringify(hc.pxMul)}${hc.glErrors && hc.glErrors.length ? ` glErrors=${JSON.stringify(hc.glErrors)}` : ''}`
            : ` top=${JSON.stringify(hc.top)} bot=${JSON.stringify(hc.bot)}${hc.mainTop ? ` mainTop=${JSON.stringify(hc.mainTop)} mainBot=${JSON.stringify(hc.mainBot)}` : ''}${hc.glErrors && hc.glErrors.length ? ` glErrors=${JSON.stringify(hc.glErrors)}` : ''}`;
        console.log(`  [${tag}] ${hc.name}${detail}`);
      }
      if (report.error) console.error(`  ERROR: ${report.error}`);
    }
    process.exit(report.ok ? 0 : 1);
  })
  .catch((err) => {
    if (JSON_MODE) {
      process.stdout.write(JSON.stringify({ ok: false, error: String(err.message || err) }, null, 2) + '\n');
    } else {
      console.error(`WebGL2 Shader Gate ERROR: ${err.message || err}`);
    }
    process.exit(1);
  });
}
