# Invar Official Website (`website/`)

[invar.style](https://invar.style) is itself an Invar app: pure Pion compiled to wasm32 and drawn with WebGPU (WebGL2 where
there is none), the same retained GPU pipeline as the native hosts. No DOM widgets: the HTML only loads the app.

## Layout
- `website/app/` — the site (`invar_site_app`), in the manner of [Invar UI](https://afk-surf.github.io/invar-ui/): one
  white page, one sans (Inter, stock glyphs; its text end as face 1, its display end as face 11 for the title), two
  columns: the mark, the ways on and each section's name in the first, its matter in the next. White space alone sets the
  sections apart. Less is more: no glass, no shader and no clip, so that a slow machine draws it as easily as a fast
  one. What moves: the title and the wall come in once the page is seen, and a look
  chosen turns the wall's colours and corners a card after another, from one corner to the other, with nothing laid
  out again; none of it under reduced motion. Its `ui::Tester` suite audits the page from 320 to 1920 wide in both
  languages with `assert_ui_craft`, presses everything there is to press, and checks that the page rests.
  - `main.pion`: the entry; `site.pion`: the page's state and its parts in order; `places.pion`: the nodes by name, the
    glide of a link and `?at=`; `look.pion`: the five looks and the turn between them; `wall.pion`: the first screen's
    cards; `sections.pion`: what follows it; `media.pion`: pictures asked for only as they near the screen.
- `website/src/main.pion` — the bundler (`invar_site`): content-names every file the page loads into `assets/`
  (FNV-1a, `name.<8 hex>.ext`), writes `_headers` (`/assets/*` immutable for a year, the page `no-cache`), fills the
  loader in and copies the Studio beside it.
- `website/web/index.html` — the loader: the app's `.wasm` fetched by the head's first script and compiled as it
  streams, the host script deferred, Inter and the runtime modules preloaded, white from the first paint, a mark and a thin bar only after 180 ms. It answers the app's `hostapi::env("asset:<name>")` with each
  picture's hashed name and `site:pion` / `site:studio` with the links (never from the address).
- `website/web/assets/` — fonts, the favicon, the shipped apps' pictures.
- `website/phone_demo/` — the standalone `packages/lg` iOS 27 demo app and its Apple UI and 60 fps motion gates.

## Build
```sh
# 1. The app (release: wasm-opt -Oz when found; JS runtime minified when esbuild is found, INVAR_ESBUILD or PATH)
python3 scripts/invar web build --pkg website/app --out out/app
# 2. The Studio (optional)
python3 scripts/invar web build --pkg packages/lg_web --out out/studio
# 3. The site
pionc run website -- website/dist --app-dir out/app --studio-dir out/studio --pion-url https://pion.run
```
For consistent tool selection, pass `--no-auto-tools` to both web builds. This skips Brotli and disables
automatic discovery of wasm-opt and esbuild (including the compiler's search under `~/.moon`). To keep either
optimization, set `PION_WASM_OPT` or `INVAR_ESBUILD` to an absolute path to a pinned version. Keep the compiler,
dependencies and compression library fixed when comparing bytes.

`--wasm <app.wasm>` (or `--app-wasm`) takes the app's `.wasm` from elsewhere; `--shell-only` writes the page and its
media without the app (layout and copy checks). Deep links open a part: `?at=apps|start` (scrolled to;
`?at=handoff`, the old page's name for the way in, goes to `start`), `?lang=zh`.

Moving from the DOM site's bundler: `--wasm` now takes the site app's `.wasm` (it took `brand_rt.wasm`); `--web-rt` is
gone (the runtime comes with `--app-dir`, minified there); `--phone-dir` is gone (the phone demo is a standalone app of its
own, `website/phone_demo`, not part of the site). `--studio-dir`, `--pion-url`, `--studio-url`, `--src` and `--shell-only` are as they were.

## Verify
```sh
sh website/run_e2e.sh pionc
```

## Fonts
The site is built from this repository in Inter. invar.style itself is set in Suisse Int'l, a licensed typeface whose
files are not in this repository: when it is deployed they take the place of `inter.woff2` and `inter-display.woff2`.

`website/web/assets/inter.woff2` is a site-only subset of Inter 4.1 (`InterVariable.ttf`, `4.001;git-9221beed3`): Latin plus the `→` `↗` arrows the copy uses, only the OpenType features the page uses, weight axis limited to 400–700 (41 KB instead of the 90 KB general-purpose `web/inter.woff2`, which the live phone demo and Studio keep using). To regenerate it with [fontTools](https://github.com/fonttools/fonttools):
```sh
pyftsubset InterVariable.ttf --output-file=inter-site.ttf --notdef-outline --name-IDs='*' \
  --unicodes='U+0020-007E,U+00A0-00AC,U+00AE-00FF,U+2013-2014,U+2018-201D,U+2022,U+2026,U+2039-203A,U+2192,U+2197' \
  --layout-features='calt,ccmp,kern,locl,mark,mkmk,tnum,case,cv02,cv03,cv04,cv11,ss03'
fonttools varLib.instancer inter-site.ttf wght=400:700 -o inter-site-400-700.ttf
fonttools ttLib.woff2 compress -o website/web/assets/inter.woff2 inter-site-400-700.ttf
```

The title and the large figure use `website/web/assets/inter-display.woff2` (face 11): the same Inter at its display end
(`opsz` 32), printable ASCII, weight axis 400–500, 15 KB. To regenerate it:
```sh
pyftsubset InterVariable.ttf --output-file=inter-32.ttf --notdef-outline --name-IDs='*' \
  --unicodes='U+0020-007E' --layout-features='calt,kern,tnum'
fonttools varLib.instancer inter-32.ttf opsz=32 wght=400:500 -o inter-32-400-500.ttf
fonttools ttLib.woff2 compress -o website/web/assets/inter-display.woff2 inter-32-400-500.ttf
```
A character outside that list falls back to the system font (as Chinese does), so extend `--unicodes` when the copy
needs a new symbol.

The clock, file sizes and four CLI lines use JetBrains Mono 2.211 at weight 400 (face 3). If a new
monospaced string needs more than printable ASCII, extend the range below. Keep a one-unit variable
weight range (400–401) and the glyph names. In Chrome on macOS, a static instance changes measured
advances and dropping glyph names changes rasterization at 12 and 13 px. Keep the layout features
for contextual ligatures.

To regenerate from the original variable WOFF2 in this repository, run from the repository root with
`fonttools==4.60.2` and `Brotli==1.2.1` installed.

```sh
tmpdir=$(mktemp -d)
git show b46d2ee04e637f91997ec8a86ac9ebeaab694860:website/web/assets/jetbrains-mono.woff2 > "$tmpdir/source.woff2"
python3 -m fontTools.varLib.instancer "$tmpdir/source.woff2" wght=400:401 --no-recalc-timestamp -o "$tmpdir/regular.woff2"
python3 -m fontTools.subset "$tmpdir/regular.woff2" --unicodes=U+0020-007E --layout-features='*' --name-IDs='*' --glyph-names --flavor=woff2 --output-file=website/web/assets/jetbrains-mono.woff2
rm "$tmpdir/source.woff2" "$tmpdir/regular.woff2"
rmdir "$tmpdir"
```
