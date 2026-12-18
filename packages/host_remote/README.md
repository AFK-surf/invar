# Embedded remote host

Use `host_remote` as the process's only native host. The ordinary `host` and
`film` packages install or link a different implementation of the same ABI.
On non-macOS targets `available()` returns false and `install()` leaves the
current host untouched.

On macOS the application owns the main loop. The UI runs on the main thread.

1. Register an `iv_remote_sink` with `iv_remote_configure(&sink, epoch)`.
   Use a positive epoch, `sizeof(sink)`, `IV_WIRE_V1` (or `IV_WIRE_V2`), and
   `capabilities` (`0` by default; set `IV_CAP_SHADER` on `IV_WIRE_V2` to enable
   custom shaders and shader targets, `IV_CAP_SHADER | IV_CAP_LAYER` to also
   enable `hostapi::layer_render`, and `IV_CAP_MESH` (requires `IV_CAP_SHADER`)
   to enable `hostapi::mesh_supported()` and `hostapi::mesh_draw_batch` over the
   wire; older sinks without
   `capabilities` or v1 sinks report `layer_supported() == false` and
   `mesh_supported() == false`). Enabling
   `IV_CAP_SHADER` allows
   the guest to compile and execute fragment shaders on the device GPU (up to
   `IV_MAX_COMPILE_PER_PACKET` (4) new-source programs compile synchronously on
   the encode thread per packet, and a shader can occupy the GPU until command
   buffer timeout); grant it only to guests trusted to that extent. Shader
   programs and target layers are service-scoped (epoch-scoped), shared across
   bound surfaces, and preserved across resize, full resource replays, and
   surface detach/reattach; they are cleared only on device restart /
   `iv_remote_restart` or by explicit drop ops. Shader inputs are restricted to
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
   only `IV_CAP_SHADER` without `IV_CAP_LAYER` leaves `layer_render` returning
   `false`: features built on `layer_render` (`capture_*_snapshot`,
   `perspective_3d`, `NavTransition::layered()`) attempt one call and fall back
   cleanly to their existing non-layer paths (cleanup `layer_destroy` calls on
   unsent IDs are no-ops and emit no `IV_OP_LAYER_DROP`). Uncovered
   `IV_OP_LAYER_RENDER` failure events enter an exponential cooldown
   (`2 s -> 64 s`) and emit one `OUTSIDE_GPU_RESET(0)` per event (ops already
   queued before that event do not re-trigger reset or backoff); only the first
   event after a quiet period of `>= 2 * cooldown` allows early unblock on
   `LAYER_DROP` ack (so persistent failures cause at most two back-to-back
   events before exponential backoff), and successful `LAYER_RENDER` acks do
   not reset cooldown. Granting `IV_CAP_MESH` (requires `IV_WIRE_V2` and
   `IV_CAP_SHADER`) enables `IV_OP_MESH_DRAW` (single op `<= 2 MiB`, which fits
   up to a ~228×228 `TextureWarp` grid; `1..64` commands, `vertex_count >= 1`,
   per-command `index_count >= 3` and `% 3 == 0`, sum of command index counts
   `<= n_indices`, all floats finite, reserved `c[23] == 0`, and source textures
   restricted to `0` or target layers — image/stream `TextureSource::raw` returns
   `false` even when `texture_warp_supported()` is true). Missing source layers
   on the device bind the 1×1 transparent stand-in texture without failing the
   op (`shader_mode == 1` produces opaque white on transparent input, matching
   the standalone host). Existing non-BGRA8 or mipmapped targets are rebuilt as
   BGRA8 without mipmaps and cleared. `IV_OP_FAIL_MESH_*` failures mark the
   target layer rejected (same path as `SHADER_RUN`) and do not trigger
   `LAYER_RENDER` cooldown or `OUTSIDE_GPU_RESET`. Readback (`ShaderTarget::read_rgba`) and
   `layer_upload_rgba` are unsupported over the remote wire. The record is copied.
   Keep the context alive until the last surface detaches. A null hit callback
   accepts the view bounds. A custom hit callback receives local points.
2. In the guest, call `host_remote::install()` once, then
   `ui::embed_start(make_surface)`. Use `ui::embed_attach(parent, what)` or
   `iv_remote_attach(parent, utf8_label, clear)`. Both return the window ID
   used as the wire surface ID, or -1 on failure. The parent is an NSView.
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
   guest main thread (reports may be delayed or dropped, but not reordered).
   No extra packet delivery ordering is required: the device deduplicates and
   applies ops exactly once in sequence order. One `iv_gpu` service serves a
   single guest (op sequence numbers are not shared across guests). Every command
   buffer for which `iv_gpu_encode` returns `IV_OK` must eventually be passed to
   `iv_gpu_retire` even if never committed (otherwise the uncommitted slot blocks
   subsequent encodes with `IV_NO_SPACE`). Ops piggyback on frames: a truncated
   surface (whose packet could not carry the full unacknowledged window)
   reschedules itself on the next report, or via a 100 ms fallback timer backing
   off to 6.4 s if reports stop arriving; if the host accepts a packet without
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
   resource updates, 256 ops). Check tick's result for encoding limits.
5. Use `iv_remote_request` for a receipt, `iv_remote_cancel` to withdraw it.
   Report visible presentation with `iv_remote_presented` before final
   release. Only `iv_remote_take` consumes the earned ticket. Retire each
   lease after device and consumer release, including hidden frames. On
   failure discard dependent packets and retire with `IV_CANCELED`.
   `iv_remote_abort` abandons an open frame before submission.
6. Close with `ui::embed_detach` or `iv_remote_detach`, then release the
   parent. Keep the guest loaded for the life of the process.

See [the C interface](native/iv_remote.h), [Pion guest](tests/guest/src/guest.pion)
and [offscreen host](tests/producer.m). The workspace test exercises slot
pressure, receipts and multiple windows without a device. Run
`bash packages/host_remote/tests/check.sh` for the two-process pixel and
binary checks with the workspace Pion toolchain. Set `SANITIZE=1` to
instrument native code with ASan and UBSan.
