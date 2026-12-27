# What scrolls gives way to what is beside it

In a column too short for all it holds, what scrolls down in it now ends where the column does, however many boxes are
round it. A box as tall as what it holds, with a list in it, comes out as tall as what the rest of the column leaves it.
Before, it was as tall as the whole column would let it be, as if nothing were beside it: its list ran past the column's
end by as much as the rest is tall, and its last rows never showed.

```pion
panel.box(head)                                                              // 44 tall
panel.show(open, fn(v : view::View) { ui::scroll_box(v, rows) |> ignore })   // before: 400 of a panel 400 tall; now 356
```

It is the same for a `box`, a `show`, `pick` or `each` branch, a list in several of them, lists side by side in a row, a
list that does not fill (`fill=false`), a panel up to a `max_height`, and what is laid over something, in the room it has
there. `fill()`, a height of its own and `contents=true` work as they did; none is needed for this any more.

## What is said not to shrink never gives way

`rigid()`, `shrink(0.0)` and `cuts(false)` say that a box gives way in nothing: neither it nor anything in it is ever asked
to, whatever holds it and whatever is beside it. It is as tall as it was, its list running past the column's end as before,
and a box round it that says nothing gives way for the other lists in it alone. The `shrink` of a box that says nothing is
0 as well, but nobody said so: that box gives way. (In a row these words are of the width: what is in a rigid cell gives
way down the column like the rest.)

## What may look different

- A list that was cut off ends where its column does, and scrolls to its last row. What stood under it, pushed out past
  the end, shows.
- **Several such boxes share the room evenly**, none taller than what it holds. Give one that is to be taller than the
  others `fill()` or a height.
- **A box that is to keep its height whatever is beside it** (a code block shown whole, a panel cut by what holds it)
  needs `rigid()` or a height of its own: that it says nothing did it before.
- A room half open by a share of what it holds (`View::opens`) is such a column too: a box with a list in it is as tall
  as what is open leaves it, where it was cut at both ends. `rigid()` keeps it whole, as `motion::reveal_node` does.
- A check that expects the old heights, or the fault `Tree::scroll_faults` found there, sees the new ones.

What does not scroll keeps its height, `View::holds_whole` with it: a box is never less tall than the heads and feet in it.
What gives way by its own `shrink` does so first. Nothing changes in a column with room for all it holds, or with no bound
(in another vertical scroller, a list still needs a height), nor along a row, nor in a column that wraps.

## On its way in and out

What comes in or goes out (`show`, `pick`, `each`, `View::resizes`, `View::opens`) goes straight to or from the height it
rests at. To know that height while something with a list is on its way in, each frame lays the tree out as it will be
then as well: one layout more for all that set out and arrive together (two, where something else set out to go after
them), so these add up and never multiply, however one is in another. With nothing with a list on its way in, there is
no such layout.

Limits, all of a list that is on its way together with something else:

- Something with a list set out in the same column while the first is on its way turns that way without a step, but what is
  in the first is laid out for where it goes now at once: its list, and what stands under it, moves at that moment.
- What opens or closes by a share said by hand (`View::opens`) has no end that is known. What comes in beside it rests as
  if that were over by then: where it takes longer, what came in steps to the room there is as it arrives. The two turned
  back half way are over at different times, and a list in or beside them steps as the first is; one that is in a `show`
  that was leaving is where it should be at once as that comes back. Ways that Invar knows (`show`, `pick`, `each`,
  `View::resizes`) have none of this between them.
