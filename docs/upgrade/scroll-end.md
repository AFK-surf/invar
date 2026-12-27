# A scroller whose end never shows is a fault

`Tree::scroll_faults` now reports a scroller laid out past what clips it, where the last of what it holds stays out of
sight however far it is scrolled. `Tester::scroll_faults`, `Tester::audit`, `assert_scrollable`, `assert_ui_craft`,
`lg::assert_apple_ui` and `film`'s `scrolls_held` report it too. The fault says how far the scroller ends past what
clips it, and how much of what it holds is lost there: less, where that ends with room.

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
