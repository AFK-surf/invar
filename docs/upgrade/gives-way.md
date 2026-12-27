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

## What is said not to shrink never gives way to its surroundings

`rigid()`, `shrink(0.0)` and `cuts(false)` block give-way requests from outside: an outer column or overlay never shrinks
this box or passes its give-way request through it to what is inside, so its outer height stays as it was and a box round
it that says nothing gives way only for other lists in it. If this box is itself a bounded column (for example, with an
explicit `height(...)` or `lays_out_alone()`), its own bounded internal layout still lets vertical scrollers among its
children give way as usual. The `shrink` of a box that says nothing is 0 as well, but nobody said so: that box gives way.
(In a row these words are of the width: what is in a rigid cell gives way down the column like the rest.)

## What may look different

- A list that was cut off ends where its column does, and scrolls to its last row. What stood under it, pushed out past
  the end, shows.
- **Several such boxes share the room evenly**, none taller than what it holds. To give them unequal heights, set an
  explicit height (or give *all* competing siblings `.fill().grow(...)` proportions, e.g. `a.fill().grow(2.0)` and
  `b.fill().grow(1.0)`; bare `.grow(...)` keeps each auto basis so they still split evenly, and putting `.fill()` on
  only one sets its basis to 0 and lets the auto sibling take the room).
- **A box that is to keep its height whatever is beside it** (a code block shown whole, a panel cut by what holds it)
  needs `rigid()` or a height of its own: that it says nothing did it before.
- A room half open by a share of what it holds (`View::opens`) is such a column too: a box with a list in it is as tall
  as what is open leaves it, where it was cut at both ends. `rigid()` keeps it whole, as `motion::reveal_node` does.
- A check that expects the old heights, or the fault `Tree::scroll_faults` found there, sees the new ones.

What does not scroll keeps its height, `View::holds_whole` with it: a box is never less tall than the heads and feet in it,
and when fixed non-scrolling content alone exceeds the column's height it still overflows. What gives way by its own `shrink`
does so first (including an explicitly shrinkable sibling inside an auto wrapper that also holds a fixed-height box with a
vertical scroller: add `rigid()` on the wrapper if it must not be asked to come down). Nothing changes in a column with room
for all it holds, or with no bound (in another vertical scroller, a list still needs a height), nor along a row, nor in a
column that wraps.

## On its way in and out

What comes in or goes out (`show`, `pick`, `each`, `View::resizes`, `View::opens`) goes straight to or from the height it
rests at. To know that height while something with a list is on its way in, each frame lays the tree out as it will be
then as well: one layout more for all that set out and arrive together (two, where something else set out to go after
them; plus bounded same-frame convergence—up to 8 passes per frame, stopping immediately on repeated room/rest states
without rescheduling extra frames—if a committed `View::by_room` placement changes content during layout), so these add
up and never multiply, however one is in another. With nothing with a list on its way in, there is no such layout.

Limits:

- Something with a list set out in the same column while the first is on its way turns that way without a step, but what is
  in the first is laid out for where it goes now at once: its list, and what stands under it, moves at that moment.
- What opens or closes by a share said by hand (`View::opens`) has no end that is known. What comes in beside it rests as
  if that were over by then: where it takes longer, what came in steps to the room there is as it arrives. The two turned
  back half way are over at different times, and a list in or beside them steps as the first is; one that is in a `show`
  that was leaving is where it should be at once as that comes back. Ways that Invar knows (`show`, `pick`, `each`,
  `View::resizes`) have none of this between them.
- Same-frame `View::by_room` convergence during a list animation is capped at 8 passes per frame without scheduling
  follow-up frames. On the rare frame where an unrelated `View::by_room` also changes content concurrently with an
  animating list, that frame runs up to 4 layouts (instead of 2); if a `grow(1)` column's speculative width probe crosses
  a sibling `View::by_room` width breakpoint without switching branches, state-cycle detection bounds that frame to 4–6
  layouts.
- When a competing sibling `View::by_room` changes height on the same frame the window also changes height while a list
  is animating in, the same-frame recomputation corrects the frame's geometry, but the intermediate layout pass can
  still publish a temporary `Scroll::reach` that clamps an existing scroll offset near the end.
- In `flex` directly, an absolutely positioned overlay with neither top nor bottom inset inside a containing block or
  parent with percentage `padding`/`border` resolves those percentage edges as 0 during static-position room calculation
  (point `padding`/`border` and percentage overlay `margin` work as expected).
- A statically half-open `View::opens(share)` box (e.g. `0.85..0.99`) inside a column or row that itself shrinks
  against a competing shrinkable sibling can still clip its list's tail slightly while held at that partial share,
  because its partial height is computed against its open rest height while the parent shrinks by its partial content.
- While a `View::by_room` subtree holds a live animating list with a computed `come_rest`, non-placement outside
  queries at a hypothetical width (`Tree::measured_height_of`, `Tree::y_in_held`, `Room::tall`, `View::rest_height_now`,
  `View::grows_now`) keep the currently placed branch rather than re-evaluating the room at the hypothetical width so
  live node identity, scroll position, focus, and pointer capture stay intact. Actual placement frames still commit the
  new room width and settle the outer height on the same frame.
