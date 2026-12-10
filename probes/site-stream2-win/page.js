// (the probe's pages, fourth round. Page A (the site at /): each way of getting the app's bytes to it in turn, each
// step under a deadline of its own (past it: `timeout`, and on); then what a stuck answer holds up. Page B (a second
// site view at /b): a small fetch of its own host every 250 ms throughout, its slow ones and every 4th said, so a
// stuck answer of A's is seen holding B's up or not. What they saw said as SS2 lines.)
const W = window.chrome && window.chrome.webview ? window.chrome.webview
  : { postMessage: t => window.mbuiHost.post(t), addEventListener() {}, removeEventListener() {}, releaseBuffer() {} };
const say = s => W.postMessage('SS2 ' + s);
const now = () => performance.now();
const sleep = ms => new Promise(r => setTimeout(r, ms));
const until = (f, ms) => new Promise(r => { const t0 = now(); const k = setInterval(() => { if (f() || now() - t0 > ms) { clearInterval(k); r(f()); } }, 20); });
// (a fetch read through under one deadline, the head's wait in it: `stopAfter` reads then let go; `ctl` to let go of
// it from outside)
async function measure(tag, url, deadline, stopAfter, ctl) {
  ctl = ctl || new AbortController();
  const t0 = now();
  let reads = 0, bytes = 0, first = -1, done = -1, err = '', head = -1;
  const timer = setTimeout(() => { err = err || 'timeout'; ctl.abort(); }, deadline);
  try {
    const resp = await fetch(url, { signal: ctl.signal, cache: 'no-store' });
    head = now() - t0;
    const rd = resp.body.getReader();
    for (;;) {
      const r = await rd.read();
      if (r.done) break;
      reads++; bytes += r.value.length;
      if (first < 0) first = now() - t0;
      if (stopAfter && reads >= stopAfter) { await rd.cancel(); err = err || 'cancelled'; break; }
    }
  } catch (e) { err = err || ((e && e.name || 'error') + ':' + (e && e.message || '')); }
  clearTimeout(timer);
  done = now() - t0;
  say(`fetch tag=${tag} head_ms=${head.toFixed(0)} reads=${reads} bytes=${bytes} first_ms=${first.toFixed(0)} done_ms=${done.toFixed(0)} err=${err}`);
  return { reads, bytes, first, done, err, head };
}
const incremental = m => m.reads > 3 && m.first >= 0 && m.first < m.done * 0.5 ? 1 : 0;
async function channel(kind, n, gap, bytes) {
  let got = 0, sum = 0, t0 = now(), first = -1, last = -1;
  const onMsg = e => {
    const d = e.data;
    if (!d || d.ss2 !== 'json') return;
    got++; sum += d.data.length; if (first < 0) first = now() - t0; last = now() - t0;
    W.postMessage('SS2RX ' + kind + ' ' + d.seq);
  };
  const onBuf = e => {
    const d = e.additionalData;
    const b = e.getBuffer();
    got++; sum += b.byteLength; if (first < 0) first = now() - t0; last = now() - t0;
    W.releaseBuffer(b);
    W.postMessage('SS2RX ' + kind + ' ' + d.seq);
  };
  W.addEventListener('message', onMsg);
  W.addEventListener('sharedbufferreceived', onBuf);
  W.postMessage(`SS2GO ${kind} ${n} ${gap} ${bytes}`);
  await until(() => got >= n, 4000 + n * gap * 2);
  W.removeEventListener('message', onMsg);
  W.removeEventListener('sharedbufferreceived', onBuf);
  W.postMessage(`SS2RXEND ${kind} got=${got} bytes=${sum} first_ms=${first.toFixed(0)} last_ms=${last.toFixed(0)}`);
  return got;
}
async function sse(tag, url, want, deadline) {
  const t0 = now(); const at = [];
  let err = '';
  const es = new EventSource(url);
  es.onmessage = () => at.push(now() - t0);
  es.onerror = () => { err = err || 'error'; };
  await until(() => at.length >= want, deadline);
  es.close();
  if (at.length < want) err = err || 'timeout';
  say(`sse tag=${tag} events=${at.length} first_ms=${(at[0] ?? -1).toFixed(0)} last_ms=${(at[at.length - 1] ?? -1).toFixed(0)} err=${err}`);
  return at;
}
async function pageB() {
  say('B start');
  for (let k = 0; ; k++) {
    const t0 = now();
    const ctl = new AbortController();
    const timer = setTimeout(() => ctl.abort(), 3000);
    let ok = 0;
    try { ok = (await (await fetch('/s/small?b=' + k, { signal: ctl.signal, cache: 'no-store' })).text()) === 'small' ? 1 : 0; } catch (e) { ok = 0; }
    clearTimeout(timer);
    const ms = now() - t0;
    if (!ok || ms > 300 || k % 4 === 0) say(`B-small k=${k} ok=${ok} ms=${ms.toFixed(0)}`);
    await sleep(250);
  }
}
async function pageA() {
  say('page start');
  await sleep(500);
  // 1. an event stream that ends after its 10 events (100 ms apart): as they come, or all at its end
  const ev = await sse('sse', '/s/sse?n=10&gap=100', 10, 6000);
  say(`JUDGE sse_incremental=${ev.length >= 3 && ev[0] < ev[ev.length - 1] * 0.6 ? 1 : 0} events=${ev.length}/10`);
  // 2. web messages and shared buffers (each under its own deadline: channel's)
  const j = await channel('json', 100, 10, 4096);
  const jb = await channel('jsonbig', 20, 0, 1048576);
  const s = await channel('shared', 100, 10, 65536);
  const sb = await channel('sharedbig', 20, 0, 1048576);
  say(`JUDGE channels json=${j}/100 jsonbig=${jb}/20 shared=${s}/100 sharedbig=${sb}/20`);
  // 3. a loopback HTTP server's chunked answer
  let port = 0;
  W.addEventListener('message', e => { if (e.data && e.data.ss2 === 'port') port = e.data.port; });
  W.postMessage('SS2GO loop');
  await until(() => port > 0, 3000);
  const loopUrl = q => `http://127.0.0.1:${port}/stream?${q}`;
  if (port) {
    const l = await measure('loop', loopUrl('n=40&gap=50&bytes=4096'), 8000);
    say(`JUDGE loop_incremental=${incremental(l)} reads=${l.reads} first_ms=${l.first.toFixed(0)} done_ms=${l.done.toFixed(0)} bytes=${l.bytes}/163840 err=${l.err}`);
    await measure('loop-cancel', loopUrl('forever=1&gap=50&bytes=4096'), 5000, 3);
    await sleep(800);
  } else say('JUDGE loop_incremental=0 no-port');
  // 4. an answer the app never ends, held as main holds every answer (its deferral kept till its end): beside it, a
  // small one of this view's, the loopback's (the real network stack), B's (said by B)
  {
    say('A-stuck-whole-start');
    const ctl = new AbortController();
    const stuck = measure('whole-stuck', '/s/whole/forever?gap=50&bytes=4096', 12000, 0, ctl);
    await sleep(400);
    const sm = await measure('whole-beside-same', '/s/small', 3000);
    const lp = port ? await measure('whole-beside-loop', loopUrl('n=1&gap=0&bytes=16'), 3000) : { err: 'no-port', done: -1 };
    await sleep(3000);
    say('A-stuck-whole-end');
    ctl.abort();
    await stuck;
    say(`JUDGE whole_blocks_same_view=${sm.err === 'timeout' ? 1 : 0} small_ms=${sm.done.toFixed(0)} err=${sm.err} whole_blocks_loop=${lp.err === 'timeout' ? 1 : 0} loop_ms=${lp.done.toFixed(0)} err=${lp.err}`);
    await sleep(1500);
  }
  // 5. last (it may hold WebView2's reader for good): a streamed answer the app never ends, read on WebView2's own
  // thread, which waits in it: beside it the loopback's and B's, then this view's own, then it let go
  {
    say('A-stuck-stream-start');
    const ctl = new AbortController();
    const stuck = measure('stream-stuck', '/s/forever?gap=50&bytes=4096', 15000, 0, ctl);
    await sleep(400);
    const lp = port ? await measure('stream-beside-loop', loopUrl('n=1&gap=0&bytes=16'), 3000) : { err: 'no-port', done: -1 };
    await sleep(3000);
    const sm = await measure('stream-beside-same', '/s/small', 3000);
    say('A-stuck-stream-end');
    ctl.abort();
    await stuck;
    say(`JUDGE stream_blocks_loop=${lp.err === 'timeout' ? 1 : 0} loop_ms=${lp.done.toFixed(0)} err=${lp.err} stream_blocks_same_view=${sm.err === 'timeout' ? 1 : 0} small_ms=${sm.done.toFixed(0)} err=${sm.err}`);
    await sleep(2000);
  }
  say('page done');
  window.mbuiHost.post('done');
}
if (window.mbuiHost) window.mbuiHost.post(location.pathname.startsWith('/b') ? 'alive-b' : 'alive');
if (location.pathname.startsWith('/b')) pageB(); else pageA();
