# A scroller whose end never shows is a fault

`Tree::scroll_faults` now reports a scroller laid out past what clips it, where the last of what it holds stays out of
sight however far it is scrolled. `Tester::scroll_faults`, `Tester::audit`, `assert_scrollable`, `assert_ui_craft`,
`lg::assert_apple_ui` and `film`'s `scrolls_held` report it too. The fault says how far the scroller ends past what
clips it, and how much of what it holds is lost there: less, where that ends with room.

A list in a box as tall as what it holds, a `show`, `pick` or `each` branch among them, was the usual cause where
something is beside that box. Such a box gives way now ([`gives-way.md`](gives-way.md)). What is left is a list in a box
that does not:

```pion
// before: the list ends past the foot of the panel, by the height of the head
panel.box(head)
panel.box(fn(v : view::View) { ui::scroll_box(v.height(400.0).rigid(), rows) |> ignore })

// after: the box takes what the head leaves
panel.box(head)
panel.box(fn(v : view::View) { ui::scroll_box(v.fill(), rows) |> ignore })
```

A `min_height` taller than that room is the same.

## What is judged

- **What is drawn, where it is drawn.** Room at the end is no loss: a padding, a margin, an empty box. So rows that draw
  nothing, as a test may make them, lose nothing: give them a ground.
- **As it stands with the scroller at its end.** Where that is not known before, a test scrolls it there first
  (`Tester::scroll_all_to_end`): a list that makes its rows as they come (`View::scrolls_window`), and a scroller that
  something follows (`Scroll::drawn_now`: a head that goes as its list is scrolled). `Tester::scroll_all_to_end` now goes
  on to the true end of a list whose rows come taller than it guessed.
- **Not while anything is on its way in or out.** The room that takes may cut a list for that long only.
- **Not where it can be brought into sight:** in a page that scrolls to it.
- **Not by what is round a thing that something may move,** even while that stands in its place: a sheet, a strip of
  pages, a popover (a bound offset, shift or scale, `View::drawn_off`, `View::moved_by`, `View::beside`). What cuts it
  inside that thing counts. So does what is round a thing that `View::moved_by` has brought to its place, its move over,
  where all of that thing shows, and most of the scroller.
