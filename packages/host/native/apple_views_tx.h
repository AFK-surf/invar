// Frame-scoped staging for native view geometry, glass controls, and frost overlays.
// Inside a host frame (mb_views_frame_begin/end), updates are deferred until
// mb_views_on_present(wid, 1) confirms the Metal frame presented, committing in the
// same CATransaction as the drawable. On a failed present (presented == 0), staged
// updates stay pending and the window stays marked dirty so the next frame retries
// synchronously. Outside a host frame, updates apply immediately as before.
#ifndef INVAR_APPLE_VIEWS_TX_H
#define INVAR_APPLE_VIEWS_TX_H

typedef struct {
  int active;
  int wid;
  int present_attempted;
} MBViewsFrame;

MBViewsFrame mb_views_frame_begin(int wid);
int mb_views_tx_dirty(int wid);
void mb_views_on_present(int wid, int presented);
void mb_views_frame_end(MBViewsFrame outer);

#endif
