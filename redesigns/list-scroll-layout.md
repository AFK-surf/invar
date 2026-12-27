# Complete a scroll request against the layout that owns it

A row box can change the list's size, header or keys and request a new
position in one call. Applying that change inside the box should produce the
same scroll position as applying it in an input event. For example, after
appending rows, a request to show a row should start from the offset just
requested, including when the row was already visible at the previous offset.

## Ordering

A box that owns a layout pass can mark nodes outside the box. The tree saves
those marks in `room_spill` until the layout listeners have run. A listener can
itself measure the tree. Marking the list from an earlier listener would let
it consume the request with the previous dimensions.

Use the same scheduling decision for placements and offsets outside the
measured rows. While the list itself is filling, schedule a fill after it.
While a row box is laying itself out, mark the list through the usual layout
path. The mark travels with the other changes outside the box.

A fill takes a numeric offset as soon as it reads the revision. If a row
triggers a measurement before the new dimensions take effect, a pending
mark for this very list guarantees another pass. Run the bindings and leave
the offset for that pass. A row request has its own completion check after
measurement. It can need the current pass to find its row and determine how
much room to leave below it, especially in a list sized to its content.

A position inside the mounted rows can need a new anchor even without a
fill. Wait for outstanding room and scroll marks before choosing that anchor.
A fill that consumes this revision takes precedence. It measures the new
rows and decides whether the position actually reached the end.

## Offsets and reading marks

A finite request past the old end can land in the middle of a smaller
viewport's new range. Until the fill knows that range, keep the number.
The row at the old clamped position cannot supply a reading mark for a
position that was never visible. Once the new range is known, the usual
rules for clamping and following the end apply. A later append follows only
if following is enabled and the request reached that end.

## Progress

Every explicit offset advances the scroll revision, even at the same
position. At most one callback per list waits to record the anchor. It
examines the latest revision and skips work already completed by a fill.
It never restores an earlier revision. If a fill is already scheduled, it
owns the request across a frame budget yield. Polling it in the current
frame would consume the layout pass budget.

With deferred marks, a retry joins the next snapshot of listeners. The tree
applies those marks between snapshots and limits re-entry to
`laid_passes_most`. With no deferred marks, recording the anchor needs no
extra pass. A disposed list does no further work.
