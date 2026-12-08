#!/usr/bin/env node
// Streaming HTTP in the web bridge (web/pion_host_bridge.mjs mb_web_http_open / mb_web_http_cancel) against a stub
// `fetch` answering real `Response`s with `ReadableStream` bodies: what is posted on the "http" channel (meta, each
// chunk as it arrives, end or error), request headers and bodies passed on, cancelling, and refused requests.
import assert from "node:assert/strict";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

const posted = [];
globalThis.__mbhost = {
  post: (ch, json, bytes) => posted.push({ ch, msg: JSON.parse(json), bytes: bytes ? new Uint8Array(bytes) : null }),
};

// a wasm memory stand-in: strings and bytes written at increasing offsets, read back as the runtime would
const mem = { buffer: new ArrayBuffer(1 << 16) };
let top = 8;
const put = (v) => {
  const u8 = typeof v === "string" ? new TextEncoder().encode(v) : v;
  const p = top;
  new Uint8Array(mem.buffer, p, u8.length).set(u8);
  top += u8.length + 8;
  return [BigInt(p), BigInt(u8.length)];
};
const rt = {
  getMemory: () => mem,
  readUtf8: (p, n) => new TextDecoder().decode(new Uint8Array(mem.buffer, Number(p), Number(n))),
  imports: { pion_rt: {} },
};
const { bridge } = attachHostBridge(rt);
assert.equal(rt.imports.pion_rt.mb_web_http_open, bridge.mb_web_http_open, "import attached");
assert.equal(rt.imports.pion_rt.mb_web_http_open_opts, bridge.mb_web_http_open_opts, "opts import attached");
assert.equal(typeof rt.imports.pion_rt.mb_web_http_cancel, "function", "cancel import attached");

const open = (id, method, url, headers = "", body = new Uint8Array(0)) =>
  bridge.mb_web_http_open(id, ...put(method), ...put(url), ...put(headers), ...(body.length ? put(body) : [0n, 0n]));
const openOpts = (id, method, url, headers = "", body = new Uint8Array(0), flags = 0) =>
  bridge.mb_web_http_open_opts(id, ...put(method), ...put(url), ...put(headers), ...(body.length ? put(body) : [0n, 0n]), flags);

const calls = [];
let answer = null;
globalThis.fetch = (url, init) => {
  calls.push({ url, init });
  return answer(url, init);
};
const settle = async () => {
  for (let i = 0; i < 20; i++) await new Promise((r) => setImmediate(r));
};
const of = (id) => posted.filter((p) => p.ch === "http" && p.msg.id === id);
const text = (u8) => new TextDecoder().decode(u8);

// A streamed response, chunk by chunk as the stream gives them, then its end.
{
  let push;
  answer = () =>
    Promise.resolve(
      new Response(new ReadableStream({ start(c) { push = c; } }), {
        status: 200,
        headers: { "Content-Type": "text/event-stream", "X-Trace": "t1" },
      }),
    );
  assert.equal(open(1, "GET", "https://example.com/events", JSON.stringify({ Authorization: "Bearer tok", "Last-Event-ID": "41" })), 1);
  await settle();
  assert.equal(calls.length, 1);
  assert.equal(calls[0].url, "https://example.com/events");
  assert.equal(calls[0].init.method, "GET");
  assert.deepEqual({ ...calls[0].init.headers }, { Authorization: "Bearer tok", "Last-Event-ID": "41" });
  assert.equal(Object.getPrototypeOf(calls[0].init.headers), null, "headers without a prototype");
  assert.equal(calls[0].init.body, undefined, "no body on GET");
  assert.equal(calls[0].init.credentials, "same-origin", "default credentials is same-origin");
  assert.ok(calls[0].init.signal && !calls[0].init.signal.aborted, "abortable");
  assert.deepEqual(of(1).map((p) => p.msg), [
    { id: 1, t: "meta", status: 200, headers: { "content-type": "text/event-stream", "x-trace": "t1" } },
  ]);
  push.enqueue(new TextEncoder().encode("data: one\n\n"));
  await settle();
  push.enqueue(new TextEncoder().encode("data: two\n\n"));
  await settle();
  assert.deepEqual(of(1).slice(1).map((p) => [p.msg.t, text(p.bytes)]), [["chunk", "data: one\n\n"], ["chunk", "data: two\n\n"]]);
  push.close();
  await settle();
  assert.deepEqual(of(1).map((p) => p.msg.t), ["meta", "chunk", "chunk", "end"]);
  // its id is free again
  answer = () => Promise.resolve(new Response("again", { status: 200 }));
  assert.equal(open(1, "GET", "https://example.com/again"), 1);
  await settle();
  assert.deepEqual(of(1).slice(4).map((p) => p.msg.t), ["meta", "chunk", "end"]);
}

// A POST with a body and an HTTP error status: meta 401, its body, end (not an error).
{
  answer = () => Promise.resolve(new Response('{"error":"denied"}', { status: 401 }));
  const body = new TextEncoder().encode('{"q":"x"}');
  assert.equal(open(2, "POST", "https://example.com/api", JSON.stringify({ "Content-Type": "application/json" }), body), 1);
  await settle();
  const c = calls[calls.length - 1];
  assert.equal(c.init.method, "POST");
  assert.equal(text(c.init.body), '{"q":"x"}', "body passed on");
  assert.deepEqual(of(2).map((p) => [p.msg.t, p.msg.status ?? null]), [["meta", 401], ["chunk", null], ["end", null]]);
  assert.equal(text(of(2)[1].bytes), '{"error":"denied"}');
}

// Cancelled mid-stream: the fetch aborted, nothing more posted (no error for the abort).
{
  let push;
  let signal;
  let streamCancelled = 0;
  answer = (_url, init) => {
    signal = init.signal;
    return Promise.resolve(new Response(new ReadableStream({ start(c) { push = c; }, cancel() { streamCancelled++; } }), { status: 200 }));
  };
  assert.equal(open(3, "GET", "https://example.com/forever"), 1);
  await settle();
  push.enqueue(new Uint8Array([1, 2, 3]));
  await settle();
  assert.deepEqual(of(3).map((p) => p.msg.t), ["meta", "chunk"]);
  bridge.mb_web_http_cancel(3);
  assert.ok(signal.aborted, "aborted");
  await settle();
  assert.ok(streamCancelled >= 1, "the body's stream let go");
  try { push.enqueue(new Uint8Array([4])); } catch {}
  await settle();
  assert.deepEqual(of(3).map((p) => p.msg.t), ["meta", "chunk"], "nothing after cancel");
  bridge.mb_web_http_cancel(3); // again: nothing
  bridge.mb_web_http_cancel(12345); // never opened: nothing
}

// A failed request: one error, nothing else.
{
  answer = () => Promise.reject(new TypeError("Failed to fetch"));
  assert.equal(open(4, "GET", "https://unreachable.example/"), 1);
  await settle();
  assert.deepEqual(of(4).map((p) => p.msg), [{ id: 4, t: "error", message: "Failed to fetch" }]);
}

// A "__proto__" header name is a header like any other: no prototype changed, nothing polluted.
{
  answer = () => Promise.resolve(new Response("ok", { status: 200 }));
  assert.equal(open(8, "GET", "https://example.com/p", '{"__proto__":"x","constructor":"y"}'), 1);
  await settle();
  const hs = calls[calls.length - 1].init.headers;
  assert.equal(Object.getPrototypeOf(hs), null);
  assert.equal(Object.getOwnPropertyDescriptor(hs, "__proto__").value, "x", "kept as a header");
  assert.equal(hs.constructor, "y");
  assert.equal({}.x, undefined, "Object.prototype untouched");
  assert.deepEqual(of(8).map((p) => p.msg.t), ["meta", "chunk", "end"]);
}

// Refused: an id in use, a bad id, no method or URL, headers that are not a JSON object; no fetch without one.
{
  let push;
  answer = () => Promise.resolve(new Response(new ReadableStream({ start(c) { push = c; } }), { status: 200 }));
  assert.equal(open(5, "GET", "https://example.com/a"), 1);
  const n = calls.length;
  assert.equal(open(5, "GET", "https://example.com/b"), -1, "id in use");
  assert.equal(open(0, "GET", "https://example.com/b"), -1, "id 0");
  assert.equal(open(6, "", "https://example.com/b"), -1, "no method");
  assert.equal(open(6, "GET", ""), -1, "no url");
  assert.equal(open(6, "GET", "https://example.com/b", "not json"), -1, "headers not json");
  assert.equal(open(6, "GET", "https://example.com/b", "[1]"), -1, "headers not an object");
  assert.equal(calls.length, n, "nothing fetched for refused requests");
  bridge.mb_web_http_cancel(5);
  push.close();
  const f = globalThis.fetch;
  delete globalThis.fetch;
  assert.equal(open(7, "GET", "https://example.com/"), 0, "no fetch: unsupported");
  globalThis.fetch = f;
}

// Explicit opt-in credentials: "include" via mb_web_http_open_opts (flags=1); unknown flags refused.
{
  answer = () =>
    Promise.resolve(
      new Response(new ReadableStream({ start(c) { c.enqueue(new TextEncoder().encode("event: ok\n\n")); c.close(); } }), {
        status: 200,
        headers: { "Content-Type": "text/event-stream" },
      }),
    );
  const n0 = calls.length;
  assert.equal(openOpts(9, "GET", "https://api.example.com/stream", "", new Uint8Array(0), 2), -1, "unknown flag bit 1 refused");
  assert.equal(openOpts(9, "GET", "https://api.example.com/stream", "", new Uint8Array(0), -1), -1, "negative flags refused");
  assert.equal(openOpts(9, "GET", "https://api.example.com/stream", "", new Uint8Array(0), 1.5), -1, "non-integer flags refused");
  assert.equal(openOpts(9, "GET", "https://api.example.com/stream", "", new Uint8Array(0), "1"), -1, "string flags refused");
  assert.equal(openOpts(9, "GET", "https://api.example.com/stream", "", new Uint8Array(0), NaN), -1, "NaN flags refused");
  assert.equal(calls.length, n0, "refused flags do not call fetch");

  assert.equal(openOpts(9, "GET", "https://api.example.com/stream", "", new Uint8Array(0), 0), 1, "flags=0 same-origin");
  await settle();
  assert.equal(calls[calls.length - 1].init.credentials, "same-origin", "flags=0 sets same-origin");
  assert.equal(calls[calls.length - 1].init.redirect, undefined, "flags=0 preserves default browser redirect behavior");

  const body = new TextEncoder().encode('{"hello":true}');
  assert.equal(openOpts(10, "POST", "https://api.example.com/session", '{"Content-Type":"application/json"}', body, 1), 1, "flags=1 include");
  await settle();
  const c = calls[calls.length - 1];
  assert.equal(c.init.credentials, "include", "flags=1 sets credentials: include");
  assert.equal(c.init.redirect, "error", "flags=1 fails closed on redirects");
  assert.equal(text(c.init.body), '{"hello":true}', "body preserved with credentials: include");
  assert.deepEqual(of(10).map((p) => p.msg.t), ["meta", "chunk", "end"]);

  // Redirect failure on credentialed request (fetch with redirect: "error" rejects on 3xx) posts a clean error event.
  answer = (_url, init) => {
    assert.equal(init.credentials, "include");
    assert.equal(init.redirect, "error");
    return Promise.reject(new TypeError("redirect mode is set to error"));
  };
  assert.equal(openOpts(11, "GET", "https://api.example.com/bounce", "", new Uint8Array(0), 1), 1, "flags=1 redirect reject");
  await settle();
  assert.deepEqual(of(11).map((p) => p.msg), [{ id: 11, t: "error", message: "redirect mode is set to error" }]);
}

await settle();
assert.ok(posted.every((p) => p.ch === "http"), "only the http channel");
console.log("test-http-bridge: ok");
