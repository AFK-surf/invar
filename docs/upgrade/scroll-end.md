# A scroller whose end never shows is a fault

`Tree::scroll_faults` now reports a scroller that is laid out past what clips it: the last of what it holds stays out of
sight, however far it is scrolled. `Tester::scroll_faults`, `Tester::audit`, `assert_scrollable`, `assert_ui_craft` and
`lg::assert_apple_ui` report it too. A test that fails for it now is right to: the page had this fault before, and the
fault says by how much.

The usual cause is a list in a `show`, `pick` or `each` branch with something beside it. The branch is a box of its own,
as tall as all of what holds it, not as what its siblings leave:

```pion
// before: the list ends past the foot of the panel, by the height of the head
panel.box(head)
panel.show(open, fn(v : view::View) { ui::scroll_box(v, rows) |> ignore })

// after: the branch has no box, and the list takes what the head leaves
panel.box(head)
panel.show(open, fn(v : view::View) { ui::scroll_box(v, rows) |> ignore }, contents=true)

// or, for a branch with a way in or out (it needs its box): the box takes what the head leaves
panel.box(head)
panel.show(open, fn(v : view::View) { ui::scroll_box(v.fill(), rows) |> ignore }, leave=200.0)
```

These are no faults:

- what the scroller holds ends with a padding at least as long as what is cut off (room for a bar over the page's foot);
- the scroller is in a page that scrolls to it;
- the scroller, or a box between it and what cuts it off, has a bound offset, is drawn off its place (a sheet half up, a
  page slid aside), or is on its way in, out or to its place.
