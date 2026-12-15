# Working in `packages/host` (for agents)

Rules for the hosts' renderers beside the root `AGENTS.md` (§1.5: the four renderers in lockstep). Rules only.

## Adaptive glass settling

- Settling (an adaptive slot's state easing after its backdrop changed) begins conservatively, never per guess of
  what the slot samples: on GLES, Metal and WebGL2 whenever its group's capture is made again or another kept one is
  shown; on D3D11 where an instance reaching its box, grown by its blur reach (3 sigma + 2, or 3 sigma + 8 of the
  dual-scale wide blur when active), changed.
- It ends by value on GLES, Metal and WebGL2: the update's state is read back asynchronously (never waited for; via
  PBO + fence sync on WebGL2) at a change after a 60 ms rest and once the slot has held still 60 ms; it is settled
  once the read back shows it no longer moves. D3D11 (and WebGL2 contexts without async PBO read back) end it by
  time (0.42 s): the same pixels, a few more frames drawn.
