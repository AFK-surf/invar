# Lines at the system's larger sizes of words

At the system's size of words 1 nothing changes. At a larger one (Android's font size, Windows' Text size, Linux's text
scaling) a line said in points now keeps the share of its words' size it was said at, as Compose has it. Before, it went
through the curve of the sizes by its own height, which grows large sizes less than small ones, so lines closed up as
words grew:

| Said, size on line | At 1.3, before | now | At 2, before | now |
|---|---|---|---|---|
| 16 on 24 | 20.2 on 26.4 | 20.2 on 30.3 | 28 on 36 | 28 on 42 |
| 24 on 28 | 26.4 on 28.8 | 26.4 on 30.8 | 36 on 37.3 | 36 on 42 |

Lines never said, said 0, or said as a share (`line=-1.4`) are as they were.

## What to look for

- **A box of a fixed height round several lines** may be too low at a larger size. The check of words beside their box
  says so in a `ui::Tester` with `t.set_font_scale(1.5)`. Say the height as a least one (`min_height`).
- **A line said through `sp_from`**, to have it drawn so many points high, comes out taller than asked. Say the share, or
  the way back from `sp_line_at`:

```pion
// before
let look = view::WordsLook::of(size, line=ui::sp_from(scale, px))

// after: the share of the words' size, at every size of words
let look = view::WordsLook::of(size, line=-1.4)

// after: so many points high, whatever the size of words
let look = view::WordsLook::of(size, line=px * size / ui::sp_at(scale, size))
```

- **What lays out round lines measured by hand** reads their height as `ui::sp_line_at(scale, size, line)`, as it reads
  their size as `ui::sp_at(scale, size)`, and no longer as `ui::sp_at(scale, line)`.
