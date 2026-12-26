# The segmented thumb rests on what is chosen

`lg::Segmented`'s thumb went to the segment a tap or a drag asked for and stayed there, whether or not `on_select` took
it. It goes where `selected` says now: back where the choice is refused, on to another segment where the owner chooses
that one. Nothing to change where `on_select` sets the choice at once, or refuses it.

A control given no `selected`, or one that never changes, has its thumb go back after every tap: give it a signal that
`on_select` sets.

If your app calls `press()` on the `drag=` it supplies, lifting a finger no longer lowers the lens for it.
Call `release()` on that drag when the app is done holding the lens up.

Where the choice is set later, once it is saved, the thumb starts back meanwhile and goes on as it is set. To have it go
there at once, show the choice before it is saved:

```pion
// before
let chosen = signals::signal(0)
lg::Segmented(p, labels=words, selected=chosen, on_select=fn(i) {
  save(i, fn(ok) { if ok { chosen.set(i) } })
})

// after: put back where the save fails
let chosen = signals::signal(0)
let shown = signals::optimistic(fn() { chosen.get() })
lg::Segmented(p, labels=words, selected=shown, on_select=fn(i) {
  let settle = shown.set_value(i)
  save(i, fn(ok) {
    if ok { chosen.set(i) }
    settle()
  })
})
```
