# A field that is left keeps what was half typed in it

A word half typed with an input method ("nihao", no candidate chosen yet) was lost as its field was left: another field
pressed, a page opened over it, a finger scrolling its page. It stays now, put in as `Field::commit_composing` puts it
in, and its `edited` and `edit` are told of it. What reads `text()` as `focused()` turns false finds it there. A field
that is read only or disabled, and a secret, still lose it.

Where the field's own view goes away it stays as well, in the `Field`. Nobody is told of it then: `edited` and `edit`
went with the view. An app that still wants those words reads `text()`.

Nothing to change in most apps. One that wrote the word back itself as the field was left has it twice: take that out.

Where the word is to go as the field is left (a search given up), say so first:

```pion
// before
cancel.on_press(fn() { search.let_go() })

// after
cancel.on_press(fn() {
  search.compose("")
  search.let_go()
})
```

What says that a field is read only or disabled (`read_only_by`, `disabled`, `View::presses` of it or of what holds it)
is asked once more as the field is left or goes with a word half typed in it. By then the app may have cleared what its
page is shown by, as on a page that leaves over a while. It has to have an answer for that too:

```pion
// before
page.show(fn() { row.get() is Some(_) }, fn(v) {
  ui::field(v, name, disabled=fn() { row.get().unwrap().locked })
}, at_once=true)

// after
page.show(fn() { row.get() is Some(_) }, fn(v) {
  ui::field(v, name, disabled=fn() { row.get() is Some(r) && r.locked })
}, at_once=true)
```
