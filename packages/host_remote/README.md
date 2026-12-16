# Embedded remote host

Use `host_remote` as the process's only native host. The ordinary `host` and
`film` packages install or link a different implementation of the same ABI.
On non-macOS targets `available()` returns false and `install()` leaves the
current host untouched.

On macOS the application owns the main loop. The UI runs on the main thread.

1. Register an `iv_remote_sink` with `iv_remote_configure(&sink, epoch)`.
   Use a positive epoch, `sizeof(sink)` and `IV_WIRE_V1`. The record is copied.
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
4. In the device process bind the surface with the lease's generation.
   Use the wire frame's pixel dimensions and the lease's slot. On resize
   discard old mappings and rebind. On device restart discard old mappings,
   call `iv_remote_restart(larger_epoch)` once for all surfaces, and bind
   the new generations. ImageIO decodes in memory on a serial CPU queue.
   Images are shared by UI windows and mirrored into each surface. The
   complete live image, glyph and instance set must fit wire v1 (8 MiB,
   256 resource updates). Check tick's result for encoding limits.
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
