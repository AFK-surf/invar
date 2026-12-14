// Layer ids of pictures of a window's frame shown (ui's capture_frame_snapshot, the first half of its snapshot band):
// the only layers a renderer draws with the window's adaptive glass and bare words' state, read only, where they are
// its size and scale; a picture of a subtree, whatever its size, is drawn stateless as any other layer. Kept apart from
// the hosts' shared headers so only the renderers that read it build again when it changes.
#ifndef MB_FRAME_SNAP_IDS_H
#define MB_FRAME_SNAP_IDS_H
#define MB_FRAME_SNAP_ID_MIN 1048576
#define MB_FRAME_SNAP_ID_MAX 1572863
#endif
