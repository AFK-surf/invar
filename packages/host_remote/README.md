# Embedded remote host

Use `host_remote` as the process's only native host. The ordinary `host` and
`film` packages install or link a different implementation of the same ABI.
It runs on macOS (AppKit views) and Windows (no window: logical surfaces fed
by the `iv_remote_input_*` calls, wire v1 and v2 producer); on other targets
`available()` returns false and `install()` leaves the current host untouched.

On macOS the application owns the main loop. The UI runs on the main thread.

1. Register an `iv_remote_sink` with `iv_remote_configure(&sink, epoch)`.
   Use a positive epoch, `sizeof(sink)`, `IV_WIRE_V1` (or `IV_WIRE_V2`), and
   `capabilities` (`0` by default; set `IV_CAP_SHADER` on `IV_WIRE_V2` to enable
   custom shaders and shader targets, `IV_CAP_SHADER | IV_CAP_LAYER` to also
   enable `hostapi::layer_render`, and `IV_CAP_MESH` (requires `IV_CAP_SHADER`)
   to enable `hostapi::mesh_supported()` and `hostapi::mesh_draw_batch` over the
   wire; older sinks without
   `capabilities` or v1 sinks report `shader_supported() == false`,
   `layer_supported() == false`, `layer_render_supported() == false`, and
   `mesh_supported() == false`). Embedders that need larger full-screen targets
   (for example, root-level 2D `effect_layer` on 6K displays where two 6016×3384
   8-bit layers take ~155 MiB) can raise the service live-bytes budget by setting
   `live_bytes` on **both** `iv_gpu_device` and `iv_remote_sink` to the same value
   in `[IV_GPU_LIVE_BYTES (128 MiB), IV_GPU_LIVE_BYTES_MAX (1 GiB)]` (`0` or an
   older `struct_size` defaults to `128 MiB`; out-of-range values fail closed with
   `IV_INVALID`; re-calling `iv_remote_configure` takes the new value and
   `iv_remote_restart` preserves it). When granting `IV_CAP_SHADER`, re-calling
   `iv_remote_configure` after any op has been sent in the current epoch returns
   `IV_STALE`, so delayed reports from the prior configuration cannot acknowledge
   newly numbered ops: pass a newer epoch to reconfigure, or use
   `iv_remote_restart(newer_epoch)` to restart the existing configuration. A
   configuration without `IV_CAP_SHADER` is still accepted in that epoch;
   granting `IV_CAP_SHADER` again in it still returns `IV_STALE`. This limit bounds three concurrent device
   ledgers (live surface textures + target layers, pending-retire resources, and
   shared intermediates), so peak unified memory can reach ~2–3× the configured
   value. The device does not advertise its `live_bytes` to the guest, so
   mismatches are not detected automatically: if guest > device, ops between the
   two limits pass guest pre-checks, fail on the device with
   `IV_OP_FAIL_LAYER_BUDGET`, and cause the guest to block that layer with
   `2 s -> 64 s` reset backoff without ever converging; if guest < device, ops
   between the two limits are rejected locally by the guest (returning `0`, no
   report, no reset) and the extra device headroom goes unused. The `16 MiB` /
   `12 MiB` unacknowledged op windows, `2 MiB` single `LAYER_RENDER` /
   `MESH_DRAW` cap, `8 MiB` packet cap, and 3D ledgers do not scale with
   `live_bytes`. Enabling
   `IV_CAP_SHADER` allows
   the guest to compile and execute fragment shaders on the device GPU (up to
   `IV_MAX_COMPILE_PER_PACKET` (4) new-source programs compile synchronously on
   the encode thread per packet, and a shader can occupy the GPU until command
   buffer timeout); grant it only to guests trusted to that extent. Wire v2
   accepts `IV_SHADER_LANG_MSL` (1) and `IV_SHADER_LANG_HLSL` (2) in
   `IV_OP_PROGRAM`. Allowing `IV_SHADER_LANG_HLSL` widens the set of valid v2
   packets: older decoders that do not recognize `2` reject the whole packet
   (`iv_wire_inspect` also rejects it and `iv_wire_import_frames` returns `0`).
   `IV_CAP_SHADER` alone does not advertise which shader language the playback
   side supports, so an embedder granting `IV_CAP_SHADER` to a Windows producer
   must pair it with a playback device that can execute HLSL programs (the
   in-tree D3D11 playback device accepts wire v2 `IV_CAP_SHADER` with HLSL,
   `IV_CAP_LAYER`, `IV_CAP_MESH`, `IV_CAP_GPU3D`, and `IV_CAP_IMPORT`
   (`IV_CAP_LAYER`, `IV_CAP_MESH`, and `IV_CAP_IMPORT` each require
   `IV_CAP_SHADER`; granting `IV_CAP_GPU3D` requires wire v2 +
   `IV_CAP_SHADER | IV_CAP_LAYER`, while runtime 3D needs an
   `iv_gpu_device.gpu3d_api` table that adopts the device -- creation still
   succeeds with `gpu3d_api == NULL` or a failed adoption and reports runtime
   `gpu3d_caps == 0` in the first report; on D3D11, `IV_CAP_IMPORT` lends a
   same-device `ID3D11Texture2D` without keyed mutex or flush, mesh
   dynamic buffers are outside `live_bytes`, target bytes are estimated, mesh
   draws do not soft-fail with `IV_NEED_FULL`, mesh pipeline readiness is
   per-service with first-use shader compile and persistent failure within an
   epoch, and 3D ops take effect in sequence without carrying-frame rollback
   (see `iv_gpu.h`); when a
   lens child references an offscreen layer, Windows passes skip that child
   (matching standalone Windows), whereas Metal draws it when the referenced
   layer is present). Windows shader producers require
   HLSL source; an empty HLSL string fails shader creation with no MSL fallback.
   On Windows, op-stream timers fire inside `iv_remote_tick`, so re-entrant
   `iv_remote_restart`, `iv_remote_resize`, or `iv_remote_configure` calls from
   a timer-driven notification are refused by the in-tick guard (unlike macOS,
   where timers run on the main dispatch queue outside a tick). For shader
   source UTF-8 validation, the macOS host uses Foundation's `NSString` (which
   accepts a lone `0xA9` byte on tested macOS versions), whereas the Windows
   host uses strict RFC 3629 validation and rejects it. Metal reports
   `IV_OP_FAIL_COMPILE` for a wire-valid non-MSL program and removes any
   existing program with the same ID. It continues processing the packet in
   sequence. Shader programs and target layers are service-scoped
   (epoch-scoped), shared across bound surfaces, and preserved across resize,
   full resource replays, and surface detach/reattach; they are ordinarily
   cleared on device restart / `iv_remote_restart` or by explicit drop ops
   (except that a failed `IV_OP_PROGRAM` for an existing ID, whether due to
   invalid UTF-8, compile failure, or a non-MSL language on Metal, removes the
   previous program). Shader inputs are restricted to
   `0` or target layers (image and backdrop IDs are rejected by `shader_run` and
   wire validation); when `IV_CAP_SHADER` is granted, backdrop IDs must be
   `<= IV_LAYER_TEX_BASE`. If no surface is currently attached, queued ops wait
   in the unacknowledged window until the next surface attaches. Drop ops bypass
   the window count/byte caps so device objects cannot leak when the window is
   full; when the window is full, `shader_create` and `shader_run` return false
   transiently (backpressure) and may be retried on a later frame. Report
   records do not carry an object generation, so immediate ID reuse after
   destruction could attribute a late failure to the new object (the UI layer
   allocates IDs monotonically with wraparound). A shader target rendered in one
   window and displayed in another window repaints in the second window only
   when that window has damage (matching the standalone host). If op traffic
   sustainedly exceeds the per-packet prefix caps (256 ops / 64 KiB / 4 unacked
   programs), every packet is truncated and affected surfaces fall back to
   full-frame redraws (correct output, reduced incremental efficiency). Granting
   `IV_CAP_SHADER | IV_CAP_LAYER` enables `IV_OP_LAYER_RENDER` (single op
   `<= 2 MiB` / `8191` instances, unacknowledged window `<= 16 MiB`, stateless
   offscreen encoding without whole-window adaptive glass borrowing, so
   `capture_frame_snapshot` uses default adaptive glass/ink polarity). Granting
   only `IV_CAP_SHADER` without `IV_CAP_LAYER` leaves
   `hostapi::layer_render_supported() == false` (and `layer_render` returning
   `false`): features built on `layer_render` (`effect_layer`, `Effect::warp`,
   `capture_*_snapshot`, `perspective_3d`, `NavTransition::layered()`,
   `reveal`) query `layer_render_supported()` first and fall back directly to
   their non-layer paths without issuing any `layer_render` call (if
   `layer_render` is ever invoked directly or fails transiently when supported,
   cleanup `layer_destroy` calls on unsent IDs remain no-ops and emit no
   `IV_OP_LAYER_DROP`). All three layer-write
   ops (`SHADER_RUN`, `LAYER_RENDER`, `MESH_DRAW`) share unified failure
   recovery via report v2 (`IV_REPORT_MAX = 8192`, 56 B header + 16 B records
   carrying `seq_lo` and monotonic `fail_total`): covered failures (superseded
   by a newer non-failed whole-target overwrite — `SHADER_RUN`, `LAYER_RENDER`,
   `MESH_DRAW` with `IV_MESH_FLAG_CLEAR` — or `LAYER_DROP` to the same target)
   are ignored; uncovered hard failures block only that target layer for an
   exponential per-layer cooldown (`2 s -> 64 s`), emit `outside_layer_lost(layer_id)`
   so `ui` effect layers, perspective layers, and `TextureWarp` handles take their
   flat fallback on the next frame, and schedule a delayed reset
   not before unblock plus a short ~50 ms grace (per-frame writers that rewrite
   after unblock settle without an extra reset, while one-shot targets wait at
   least one initial cooldown of 2 s before recovery so their redraw can
   succeed). A LIMIT/BUDGET failure whose only cover is a newer write still in
   flight is left to that write's record once; a second one in a row for the
   same layer, with no write to it succeeding in between, is handled at once
   (block, delayed reset, outside_layer_lost). Sliding page layers
   (NavTransition::layered) are not covered: a page whose layer write fails this
   way stays empty for the rest of the slide.
   Persistent `LIMIT`/`BUDGET` failures unblock early on any
   `LAYER_DROP` ack for another layer queued after the block began (without
   resetting cooldown) and promote any owed delayed reset to immediate; under
   workloads that drop temporary layers frequently, persistent blocks may
   unblock on the next round-trip while rate limiting remains bounded by the
   global reset throttle. Transient `PENDING`/`INTERNAL`/`CONTENT` wait out
   cooldown. Soft `IV_OP_FAIL_LAYER_INPUT_MISSING` records (emitted when any
   layer write reads a missing input layer), `content_lost`, and
   dropped/overflowed reports do not block targets and request an immediate
   reset. All `OUTSIDE_GPU_RESET(0)` notifications share a global throttle
   (immediate when no cooldown is active, at most one tail reset at cooldown
   expiry with `2 s -> 64 s` backoff and reset to `2 s` after quiet
   `>= 2 * cooldown`, bounding resets to `<= 2` per global cooldown cycle
   regardless of failing layer count). Reading a never-written layer is an
   application error and may trigger throttled resets. If an unsent head layer
   write plus the packet header and current scene instances alone exceed the
   8 MiB packet cap, it is replaced in place at the same sequence number by
   `LAYER_DROP(target)` and handled locally as a transient failure (image-upload
   pressure evicts unused images first instead of sacrificing the head write). Grant the guest (`iv_remote_configure`)
   only capabilities the device (`iv_gpu_create`) was created with; otherwise
   `iv_wire_decode` rejects packets with `IV_UNSUPPORTED`. Granting
   `IV_CAP_MESH` (requires `IV_WIRE_V2` and
   `IV_CAP_SHADER`) enables `IV_OP_MESH_DRAW` (single op `<= 2 MiB`, which fits
   up to a ~228×228 `TextureWarp` grid; `1..64` commands, `vertex_count >= 1`,
   per-command `index_count >= 3` and `% 3 == 0`, sum of command index counts
   `<= n_indices`, all floats finite, reserved `c[23] == 0`, and source textures
   restricted to `0` or target layers — image/stream `TextureSource::raw` returns
   `false` even when `texture_warp_supported()` is true). Missing source layers
   on the device bind the 1×1 transparent stand-in texture without failing the
   op (`shader_mode == 1` produces opaque white on transparent input, matching
   the standalone host) and emit a soft `IV_OP_FAIL_LAYER_INPUT_MISSING` record.
   Existing non-BGRA8 or mipmapped targets are rebuilt as BGRA8 without mipmaps
   and cleared. Readback (`ShaderTarget::read_rgba`) and
   `layer_upload_rgba` are unsupported over the remote wire. The record is copied.
   Keep the context alive until the last surface detaches. A null hit callback
   accepts the view bounds. A custom hit callback receives local points.
2. In the guest, call `host_remote::install()` once, then
   `ui::embed_start(make_surface)`. Use `ui::embed_attach(parent, what)` or
   `iv_remote_attach(parent, utf8_label, clear)`. Both return the window ID
   used as the wire surface ID, or -1 on failure. The parent is an NSView,
   given to `ui::embed_attach` as `unsafe { ui::NativeHandle::from_ptr(view) }`.
   The borrowed input view has no drawing layer. Set input policy with
   `iv_remote_flags` and update layout with `iv_remote_resize` (points and
   backing scale) when the parent's size or backing scale changes.
   To render a region, call `iv_remote_resize_with_target` instead. Pass the
   full layout size and a target in the same coordinates, including any
   sampling outsets needed by shadows, glass or blur. The view, hit tests
   and accessibility keep their full layout coordinates. Composite the
   packet at its pixel-aligned origin. Its damage is already target-local.
   A null target restores full-view rendering in one generation change.
3. On wake, schedule a later `iv_remote_tick(monotonic_ms)` on the host's
   next display tick, using the system uptime clock. Wakes coalesce.
   Use `iv_remote_set_paused(id, 1)` to keep a hidden surface bound while
   retiring leases, then pass zero to resume pending work.
   A saturated surface keeps demand until a slot retires. Use
   `iv_remote_invalidate(id)` for compositor-driven redraws including
   `iv_gpu_settling`. The packet callback must copy both borrowed values
   before returning. Queue transport off-thread, in encode order.
   Returning zero refuses the packet and schedules full replay. Never
   reenter the host from a sink callback.
4. In the device process bind the surface with the lease's generation (and enable
   matching `IV_WIRE_V2` + `IV_CAP_SHADER` on `iv_gpu_device` when enabled on the
   sink). After `iv_gpu_encode` returns `IV_OK` (once the command buffer is
   committed) and after each `iv_gpu_retire`, call `iv_gpu_take_report` and
   forward non-empty reports in take order to `iv_remote_ops_report` on the
   guest main thread (a report delivered from inside a listener callback, for
   example by a pumped message loop, is queued and read synchronously in FIFO
   order once the outer report is done, before the outermost call returns; at
   most 64 wait, and a well-formed current-epoch report past that bound is
   dropped: after the queue drains, imports not settled by then settle with
   `false`, keeping their `IV_MAX_IMPORTS` place until acknowledged or the
   stream restarts, and, with `IV_CAP_SHADER` (implied by `IV_CAP_IMPORT`), a
   throttled reset is requested; only a successful `iv_remote_configure` or
   `iv_remote_restart` discards reports queued before it; reports may be
   delayed or dropped, but not
   reordered; embedders granting `IV_CAP_IMPORT` must not drop reports — see
   item 8).
   No extra packet delivery ordering is required: the device deduplicates and
   applies ops exactly once in sequence order. One `iv_gpu` service serves a
   single guest (op sequence numbers are not shared across guests). Every command
   buffer for which `iv_gpu_encode` returns `IV_OK` must eventually be passed to
   `iv_gpu_retire` even if never committed (otherwise the uncommitted slot blocks
   subsequent encodes with `IV_NO_SPACE`). Ops piggyback on frames: a truncated
   surface (whose packet could not carry the full unacknowledged window)
   reschedules itself on the next report, or via a 100 ms fallback timer backing
   off to 6.4 s if reports stop arriving. A 3D pipeline definition keeps that
   timer running until a report covers it, because the app may be waiting for
   `Gpu3dPipeline::status()` with nothing else to draw: every surface that is not
   paused is asked for a frame with the ops, whichever sent them before, and the
   device answers ops it has already applied with a fresh cumulative report.
   With all surfaces paused the timer sleeps; the first one resumed sends the ops
   and starts it again. Otherwise, if the host accepts a packet without
   delivering it to the device, the protocol does not retransmit it on its own,
   relying on the host to later drive a full replay on that surface (as already
   required for frames) or a subsequent frame to carry the remaining
   unacknowledged prefix. A host that does not forward
   reports sees the guest's unacknowledged window fill to its cap and reject new
   shader calls cleanly without leaking or stalling frames. Use the wire frame's
   pixel dimensions and the lease's slot. On resize rebind the surface
   (`iv_gpu_bind` in place for a newer generation, or `iv_gpu_unbind` +
   `iv_gpu_bind`): service-scoped shader programs and target layers persist
   across any bind/unbind sequence.
   On device restart discard old mappings, call `iv_remote_restart(larger_epoch)` once for all surfaces, and
   bind the new generations. ImageIO decodes in memory on a serial CPU queue.
   Images are shared by UI windows and mirrored into each surface. The complete
   live image, glyph, op and instance set must fit a wire packet (8 MiB, 256
   resource updates, 256 ops). On macOS and Windows, resident images use a
   3-tier priority order (scene images outrank the head op's images, which
   outrank suffix/dropped-op and older unused images), and a `LAYER_RENDER` op
   is never emitted while any of its ready images is unbound in the surface's
   host (zero lossy `LAYER_RENDER`). A fast path preserves parent-exact caching
   whenever the frame encodes losslessly; under resource or byte pressure, the
   host falls back to lossless op-prefix binding, largest-first incremental
   pre-upload across frames, and prep-eviction so pending head ops converge
   without blocking scene rendering or livelocking on `0-op` frames. Across
   surfaces, atlas recovery first evicts unused images, allows one reset retry,
   and then yields op-only images one at a time on surfaces that still block the
   refused atlas upload. For bounded liveness, a never-sent head layer-write op
   whose own distinct ready image set cannot reside in the 8 MiB / 256-update
   replay budget is settled in place to `IV_OP_LAYER_DROP` at the end of that
   tick (1 tick), and a never-sent head op that makes no forward progress (no
   op-sequence advance and no new clean-sent head image dependency) for 4
   consecutive attempted ticks is likewise settled to `IV_OP_LAYER_DROP` with a
   throttled reset. Check tick's result for encoding limits.
5. Use `iv_remote_request` for a receipt, `iv_remote_cancel` to withdraw it.
   Report visible presentation with `iv_remote_presented` before final
   release. Only `iv_remote_take` consumes the earned ticket. Retire each
   lease after device and consumer release, including hidden frames. On
   failure discard dependent packets and retire with `IV_CANCELED`.
   `iv_remote_abort` abandons an open frame before submission.
6. Close with `ui::embed_detach` or `iv_remote_detach`, then release the
   parent. Keep the guest loaded for the life of the process.
7. **3D passes (`IV_CAP_GPU3D`, requires `IV_WIRE_V2 | IV_CAP_SHADER | IV_CAP_LAYER`)**:
   - Pass `pion_gpu_host_api_v1()` in `iv_gpu_device.gpu3d_api` (older embedders passing
     `struct_size == offsetof(iv_gpu_device, gpu3d_api)` are accepted with runtime 3D
     capability 0) and seed `iv_remote_sink.gpu3d_caps` from `iv_gpu_gpu3d_caps()`. Set
     `iv_gpu_device.wake` too: it says when a pipeline has compiled (below).
   - Device-side 3D objects are immutable (updates are full replacements). On Metal,
     destroys are deferred until slot commit/retire and uncommitted (`NotEnqueued`)
     slots roll back id tables, staging buffers, and pipeline side-tables cleanly. On
     Direct3D 11, 3D ops take effect in sequence and draws are submitted to the
     immediate context with immediate destroys and no carrying-frame rollback (see
     `iv_gpu.h` for D3D11-specific details such as `D24S8` depth attachments and the
     64 KiB uniform buffer limit).
   - Report v3 carries runtime `gpu3d_caps` at header offset 12 (reporting all capability
     bits proven end-to-end over the remote channel: `IV_G3D_CAP_SUPPORTED`,
     `IV_G3D_CAP_MSAA_4X`, `IV_G3D_CAP_FLOAT_TARGETS`, `IV_G3D_CAP_FLOAT_MSAA`, and
     `IV_G3D_CAP_BGRA8_TARGETS`; `IV_G3D_CAP_DEPTH_SAMPLE` and
     `IV_G3D_CAP_DEPTH_RESOLVE_4X` stay masked because depth attachments are internal), and
     `IV_G3D_CAP_LATE_PIPELINES` where the device compiles pipelines on other threads.
   - `IV_OP_G3D_PASS.flags` accepts any valid combination of `IV_G3D_TARGET_FLOAT16`,
     `IV_G3D_TARGET_DEPTH`, `IV_G3D_TARGET_MSAA_4X`, and `IV_G3D_TARGET_MIPMAPS`,
     admitted on both guest and device by the shared `iv_gpu3d_target_flags_allowed()`
     helper against runtime `gpu3d_caps` and `mb_gpu3d_pass_scan()`.
   - **Mixed-write rules**: writing a float16 or mipmapped layer via `SHADER_RUN` (8-bit),
     `LAYER_RENDER`, or `MESH_DRAW` rebuilds the target texture to 8-bit BGRA8 (clearing it)
     and invalidates cached 3D attachments; writing an 8-bit layer via a `FLOAT16`
     `G3D_PASS` rebuilds it to RGBA16F. Float16 and mipmapped layers can be sampled as
     inputs by `SHADER_RUN`, `MESH_DRAW`, and `G3D_PASS`.
   - **Separate 3D ledgers**: guest mirrors resource counts (`1024` buffers, `64` samplers,
     `256` pipelines) and enforces two independent live-memory budgets matching the device:
     `IV_GPU3D_LIVE_BYTES` (`128 MiB`) for 3D buffers only, and `IV_GPU3D_RT_LIVE_BYTES`
     (`1024 MiB`) for executor depth/MSAA attachments via `mb_gpu3d_calc_rt_mem` (at
     36 B/px for `BGRA8 | DEPTH | MSAA_4X` including optional 4x depth resolve as
     conservatively accounted by the producer, a 5120x2880 full-screen target uses
     530,841,600 B [506.25 MiB]; 1024 MiB fits the attachments of an 8-bit 6K full-screen target or
     several smaller targets; released on `LAYER_DROP`, target rebuild, `SHADER_RUN`
     `PROGRAM_MISSING`, `G3D_RESET`, and Metal rollback). Target color textures remain counted in
     the service-wide live-bytes budget (surface textures + target layers, plus
     matching per-ledger caps on pending-retire and shared intermediates; default
     `IV_GPU_LIVE_BYTES` = `128 MiB`, configurable up to `IV_GPU_LIVE_BYTES_MAX` =
     `1024 MiB` via matching `iv_gpu_device.live_bytes` and `iv_remote_sink.live_bytes`
     as described in step 1; 4 B/px 8-bit, 8 B/px float16 — two 6K 8-bit layers or
     one 6K float16 target need ~155 MiB and require raising `live_bytes`). Guest
     reserves a `12 MiB` 3D upload sub-quota within the `16 MiB` unacknowledged op window
     (`4 MiB` headroom for 2D layer writes), shadows buffers `<= 1 MiB` for
     `Gpu3dBuffer::update` (larger buffers return `false`), and routes `IV_OP_G3D_PASS`
     (clear-only coverage and owed-reset cancellation) and `IV_OP_FAIL_G3D_OBJECT_*`
     through the unified recovery throttle (`CONTENT` failures mark the resource failed
     without emitting a reset; `INTERNAL` failures emit a throttled `OUTSIDE_GPU_RESET(0)`,
     which marks all `ui::gpu3d` handles dead so the app recreates its buffers, samplers,
     and pipelines on its reset / `gpu_surface_epoch()` handler).
   - **Pipeline status**: the guest reads `ui::Gpu3dPipeline::status()` as `Pending` until the device's report
     says the pipeline is compiled, then as `Ready`, or as `Failed` after an
     `IV_OP_FAIL_G3D_OBJECT_CONTENT`; a report that does either asks every surface for a
     frame, paused ones for when they are resumed. A reset is no failure: the handle
     dies and its status is `None`.
   - **Where it compiles**: on threads of its own, `iv_gpu_encode` waiting for none of it. The guest keeps a pass whose
     pipeline is still compiling to itself (`ShaderTarget::draw_3d` has accepted it) and sends it once the report has
     come, so everything else goes on being drawn. `iv_gpu_device.wake` says that there is a report to take: from then
     on, on the thread that calls the service, `iv_gpu_take_report` and `iv_remote_ops_report` as after a frame (Metal:
     with the last command buffer committed). It may be called on any thread and must not call the service itself.
     Without it the guest asks every surface that is not paused for a frame, after 100, 200 and then every 400 ms, and
     the report taken with one of those brings the result.
   - Older guests with a new device, and new guests with an older device or a `gpu3d_api` without job functions, compile
     inside `iv_gpu_encode` as before, at most 2 pipelines a packet: the thread that encodes is held meanwhile. 2D
     shaders and the mesh pipelines are always compiled there.
   - Manual 125k-strand instanced hair benchmarks (not run in CI):
     - macOS / Metal: `bash packages/host_remote/tests/bench_hair/run.sh [width height]`
       (defaults to `1280 720`; also tested at `2560 1440` and `3456 2234`).
     - Windows / D3D11: `iv_d3d11_e2e_test.exe --bench-hair` (`1280 720`, `DEPTH | MSAA_4X`,
       hardware adapter).
8. **Embedder texture import (`IV_CAP_IMPORT`, requires `IV_WIRE_V2 | IV_CAP_SHADER`)**:
   - **Contract for embedders**:
     1. Grant `IV_CAP_IMPORT` on both `iv_remote_sink.capabilities` and `iv_gpu_device.capabilities` (requires `IV_WIRE_V2` and `IV_CAP_SHADER`). Reconfiguring with `IV_CAP_SHADER` (including `IV_CAP_IMPORT`) after any op has been sent in the current epoch returns `IV_STALE` (pass a newer epoch, or use `iv_remote_restart(newer_epoch)`) so delayed reports from the previous configuration cannot match reset sequence numbers.
     2. Once a frame is ready, pass its process-unique `frame` id (in `1..2^31-1`, since the app-side entry takes signed 32-bit `Int` and rejects `<= 0`) and pixel dimensions to the app over the embedder's own channel. Keep that texture immutable until released.
     3. For every packet received in the `packet` callback, call `iv_wire_import_frames(packet, len, frames, cap)` to see which frame ids the packet references. Pass all still-held referenced textures in `iv_gpu_pass.imports` (with `struct_size == sizeof(iv_gpu_pass)`) for the corresponding `iv_gpu_encode` call, omitting any already-released frame. Entries must have unique non-zero `frame` ids and at most `IV_MAX_IMPORTS` (8) entries.
     4. Each lent texture holds premultiplied-alpha sRGB pixels with a top-left origin and must not alias the pass target, backdrop, or target layer. On Metal it must be on the same `MTLDevice` as the `iv_gpu`, 2D, `MTLPixelFormatBGRA8Unorm`, shader-readable (`MTLTextureUsageShaderRead`) and not `MTLHazardTrackingModeUntracked`; the embedder ensures prior writes have completed (by handing only completed textures or encoding synchronization on the pass command buffer) and preserves read access until `iv_gpu_retire` for every pass that carried it. On Direct3D 11 it must be an `ID3D11Texture2D` created on the `iv_gpu`'s device, `DXGI_FORMAT_B8G8R8A8_UNORM` exactly, single-sample, with `ArraySize == 1` and the op's width and height at mip level 0, and without `D3D11_RESOURCE_MISC_GUARDED`, `D3D11_RESOURCE_MISC_RESTRICTED_CONTENT`, `D3D11_RESOURCE_MISC_HW_PROTECTED` or `D3D11_RESOURCE_MISC_TILED` (no bind flag is required); the embedder ensures the whole of level 0 can be read by a copy on the device's immediate context (for example, the texture is not mapped) and that earlier writes are visible to that context. The service copies during `iv_gpu_encode`, keeps no reference afterwards, takes no keyed mutex, does not flush, and does not roll a copy back when the carrying frame fails without device loss; see `iv_gpu.h`.
     5. Release a frame only after all app requests referencing that `frame` id have received `on_done` and notified the embedder via its own channel (a single `frame` id may be referenced by multiple requests), or after an embedder-chosen timeout if the app does not respond.
     6. After a device restart (new epoch), invalidate all prior frames and stop attaching them to passes.
     7. Deliver device reports (`iv_gpu_take_report` -> `iv_remote_ops_report`) in order and without drops. On Metal, commit the pass command buffer before taking a report that acknowledges its ops. On Direct3D 11, follow the wire v2 host contract in `iv_gpu.h`, which also takes a report after a failed `iv_gpu_encode` unless it returned `IV_DEVICE_LOST`. If a report cannot be delivered, restart with a new epoch (`iv_remote_restart`).
   - **Known limits**:
     - One frame at a time per `texture_import_to_target` call (up to `IV_MAX_IMPORTS` = 8 unacknowledged import ops in flight across all layers, at most one active per target).
     - The guest does not run a fallback resend timer for unacknowledged in-flight imports; if all surfaces are paused or a packet/report is dropped, the request stays pending until a subsequent frame or report arrives (or the app destroys the target).
     - Targets currently marked as 3D float16 or mipmapped targets (`g3d_layer_special_target`) cannot be used as import targets until dropped or overwritten by a standard 8-bit 2D write.
     - Rebuilding a target layer to a different shape invalidates its 3D render-target attachments (matching other 8-bit layer writes), and uncommitted pass rollback does not restore invalidated 3D attachments; guest-side 3D attachment accounting for that target may continue counting against the budget until a subsequent accepted 3D pass, layer destruction, or op-stream restart/reconfigure (matching other 8-bit writes).
     - Re-entrant delivery of `iv_remote_ops_report` from inside a listener callback is queued (FIFO, at most 64 reports) and read once the outer report is done, before the outermost call returns, so order is kept; overflowing the queue with a current-epoch report settles imports not settled by then with `false` (unknown outcome; each keeps its `IV_MAX_IMPORTS` place until acknowledged or the stream restarts) and requests a throttled reset.
     - Calling `ui::texture_import_to_target` on a target that still has an import in flight from inside a GPU reset listener returns `false`; to retry after a reset, submit the retry from that request's `on_done` callback.
     - `on_done(false)` has three distinct causes: (a) nothing written on a soft failure (missing frame, size mismatch, or unusable/aliasing texture — target unchanged), (b) target removed on a hard device failure (limit/budget/allocation/internal — handled as layer loss), or (c) unknown outcome (dropped report records, `content_lost`, device restart, reconfiguration, or target destroyed before settlement). Callers must not assume `false` leaves the target pixels untouched.
9. **Reading the widgets out on Windows** (on macOS the borrowed input view answers accessibility clients itself):
   - Set `iv_remote_input_v1.set_ax_tree` and compile [`native/iv_ax.c`](native/iv_ax.h) into the embedder, with one
     `iv_ax_tree` for each surface. Give each call to `iv_ax_tree_apply`, then raise the platform's events from
     `iv_ax_tree_changes`. On any result but `IV_AX_OK` the tree is as it was: send `iv_ax_resend_json`'s words to
     `iv_remote_input_ax_action`, and the next frame tells all of it. The reader passes over what a newer host adds.
   - Call `iv_remote_set_ax_active(0)` while nothing reads the screen, then `1` when something does: each surface
     that has drawn is told whole before the call returns, so the first query has an answer. An embedder that never
     calls it is told with every frame that changes something. `iv_remote_get_ax_counts` says what it cost, and
     whether it is active.

See [the C interface](native/iv_remote.h), [Pion guest](tests/guest/src/guest.pion)
and [offscreen host](tests/producer.m). The workspace test exercises slot
pressure, receipts and multiple windows without a device. Run
`bash packages/host_remote/tests/check.sh` for the two-process pixel and
binary checks with the workspace Pion toolchain. Set `SANITIZE=1` to
instrument native code with ASan and UBSan.
