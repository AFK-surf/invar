# Dragging a sheet or drawer closed

If `open_by` still returns true after `on_close`, `lg::Sheet` and `lg::Drawer` now spring back and remain usable.
Previously the panel could slide out of sight while still blocking the page underneath.

To accept the drag, set the open state to false in `on_close` or in a watch that runs in the same turn.
Both keep the speed of the gesture. If the app waits until a later frame to close, the panel starts back first.
