# Working in `packages/host` (for agents)

Rules for the hosts' renderers beside the root `AGENTS.md` (§1.5: the five renderers in lockstep). Rules only.

## Adaptive glass settling

- Settling (an adaptive slot's state easing after its backdrop changed) begins conservatively, never per guess of
  what the slot samples: on GLES, Metal and WebGL2 whenever its group's capture is made again or another kept one is
  shown; on D3D11 where an instance reaching its box, grown by its blur reach (3 sigma + 2, or 3 sigma + 8 of the
  dual-scale wide blur when active), changed.
- It ends by value on GLES and Metal: the update's state is read back asynchronously (never waited for) at a change
  after a 60 ms rest and once the slot has held still 60 ms; it is settled once the read back shows it no longer
  moves. D3D11, WebGL2 and WebGPU end it by time (0.42 s; bare words' veil 0.5 s): the same pixels, a few more frames drawn.
  WebGL2 never reads it back: under Chromium's multi-process command buffer `gl.getBufferSubData()` forces a
  synchronous `CommandBufferHelper::Finish` even after the PBO's fence is signalled (100-500 ms main-thread stalls).

## WebGPU capability contract

- Custom GLSL ES 3.0 fragment shaders (`H.shaderCreate`): before a canvas is bound (`!canvas`), when stopped, or on
  invalid arguments (`id <= 0` / empty GLSL), `H.shaderCreate` returns `0` without falling back. Once a canvas is bound
  under `webgpu` or `pending`, `H.shaderCreate` triggers a one-way `fallbackToWebGL2('wgpu-custom-shader')` with
  microtask-deferred `OUTSIDE_GPU_RESET` / layer-read / pointer-cancel callbacks (never synchronously re-entering WASM
  inside `GpuPass::get`), then compiles natively on the new WebGL2 context in the same call. `H.shaderRun` returns `0`
  while on `webgpu` / `pending` and also returns `0` on WebGL2 when any `LAYER_TEX` input layer is missing or destroyed
  (never silently binding `standTex`; callers recreate offscreen inputs on `OUTSIDE_GPU_RESET`). `H.shaderDestroy` is a
  no-op on `webgpu` / `pending`. Offscreen layers (`H.layerRender`), mesh batches (`H.meshDrawBatch`), async layer
  export (`H.layerReadStart`/`Take`/`Cancel`), and all core/optical shaders run natively on WebGPU.

## WebGL2 synchronous calls

- Frame rendering and glyph/cover uploads into the atlas (`texSubImage3D`) never call `gl.getError()` (nor
  `getBufferSubData`, `readPixels` or `finish`): each is a synchronous `CommandBufferHelper::Finish` round trip to the
  GPU process (up to ~1 s a frame). A put into the immutable `texStorage3D` pages allocates nothing: out of memory is
  read only where storage is made, at every `texStorage3D` of the atlas (`atlasMake`: the first context, a popup's, a
  context given back, `H.atlasPages` growing it), image textures and layers. A lost context is `isContextLost()`, a
  refused upload its throw. A window left with no atlas is tried again (at a put or on a timer, at most every 500 ms);
  whenever one is given an empty atlas, every glyph is put again in every window.
- A frame drawn again the same (settling's, `presentCached(true)`, or one the app told unchanged) over a capture
  that cannot be kept (a stream under it) is no change of backdrop unless a stream showed a frame since: else settling
  never ends.
- Exceptions, never once a frame: explicit read backs (`H.layerReadRgba`, `H.renderPixels`, shots) and a popup's
  one-time copy of the page's atlas and pictures as it opens or is given back (`slotAtlas`, `texPixels`: `readPixels`).
