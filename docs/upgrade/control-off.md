# A press on a control that is off ends on it

A control with `presses(false)` let the press through to what lay under it. It is in the way now, as it is for the eye
and for a screen reader, which reads it out as disabled. Nothing to change for a control that is off.

What is meant is a node that says it is a control (a button, a link, a checkbox, a select, a field, an option, a day) or
that it is disabled, is not kept from what is read out by `hides`, and says `presses(false)` itself. What is passed over
stays so: a node that says nothing or is a group, what lies in a page that takes no presses, what is leaving, what is
faded out whole (`alpha` or `group_alpha` at none, its own or that of what holds it). A wheel or a drag over a control
that is off still scrolls the page.

Something that is out of use for the moment, and is not to be in the way, says nothing meanwhile:

```pion
// before
v.says(view::said(.Button, label="Close")).on_press(close).presses(fn() { open.get() })

// after
v.says(view::said(.Button, label="Close")).on_press(close).presses(fn() { open.get() }).hides(fn() { !open.get() })
```

## What a group fades out whole takes no press either

`group_alpha(0)` lets the press through now, as `alpha(0)` always has. What is drawn nowhere and is there to be pressed
(a field laid over the cells that show its figures, the handle of a pane that is shut) says so on the node that takes
the press:

```pion
// before
slot.group_alpha(0.0)
ui::field(slot, code)

// after
slot.group_alpha(0.0)
ui::field(slot, code).takes_unseen(true)
```
