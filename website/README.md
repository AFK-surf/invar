# Invar Official Website (`website/`)

[invar.style](https://invar.style) is itself an Invar app: pure Pion compiled to wasm32 and drawn with WebGL2, the
same retained GPU pipeline as the native hosts. No DOM widgets: the HTML only loads the app.

## Layout
- `website/app/` — the site (`invar_site_app`): two small `packages/lg` glass islands over one full-height
  `lg::PageShell` scroll (the page's own, `Scroll::list`: nothing faded at its ends). It opens dark: the first screen's
  one moving thing is a drop of Liquid Glass (`lg::liquid_drop_node`) condensing over the mark and spreading into a
  tile in about 1.2 s, over a quiet field of light, a cool glow and a fine grid of pixels its thick edge plainly bends
  (one `ui::GpuPass::portable`, drawn only as what it shows changes, never on a clock of its own); the drop leans after
  the pointer and follows a hand that drags it, going back on a spring. Then real controls (`lg` settings, a
  now-playing glass capsule over an album, a menu: one group where the window holds it, else one over the next) and
  one write redrawing one node (a slider beside a picture of a whole-tree redraw). It ends light, on one sheet of paper risen
  over the ground: the wall of ten shipped apps (pictures and clips fetched only as they near the screen, clips played
  by the browser's own player in a native view, paused off screen), the way in and the footer. Its `ui::Tester` suite
  lints the shader for every backend, audits every part on a desktop and a phone in both languages with
  `lg::assert_apple_ui`, drives every control and checks the field stays undrawn at rest.
  (`hero.pion`, `shaders.pion`, `demos.pion`, `gallery.pion`, `media.pion`, `site.pion`)
- `website/src/main.pion` — the bundler (`invar_site`): content-names every file the page loads into `assets/`
  (FNV-1a, `name.<8 hex>.ext`), writes `_headers` (`/assets/*` immutable for a year, the page `no-cache`), fills the
  loader in and copies the Studio beside it.
- `website/web/index.html` — the loader: the app's `.wasm` fetched by the head's first script and compiled as it
  streams, the host script deferred, Inter and the runtime modules preloaded, the void (`#050507`) from the
  first paint, a mark and a thin bar only after 180 ms. It answers the app's `hostapi::env("asset:<name>")` with each
  picture's and clip's hashed name and `site:pion` / `site:studio` with the links (never from the address).
- `website/web/assets/` — fonts, the favicon, the shipped apps' pictures and clips.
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
media without the app (layout and copy checks). Deep links open a part: `?at=controls|signals|apps|start` (scrolled to;
`?at=handoff`, the old page's name for the way in, goes to `start`), `?lang=zh`.

Moving from the DOM site's bundler: `--wasm` now takes the site app's `.wasm` (it took `brand_rt.wasm`); `--web-rt` is
gone (the runtime comes with `--app-dir`, minified there); `--phone-dir` is gone (the phone demo is a standalone app of its
own, `website/phone_demo`, not part of the site). `--studio-dir`, `--pion-url`, `--studio-url`, `--src` and `--shell-only` are as they were.

## Verify
```sh
sh website/run_e2e.sh pionc
```

## Fonts
`website/web/assets/inter.woff2` is a site-only subset of Inter 4.1 (`InterVariable.ttf`, `4.001;git-9221beed3`): Latin plus the `→` `↗` arrows the copy uses, only the OpenType features the page uses, weight axis limited to 400–700 (41 KB instead of the 90 KB general-purpose `web/inter.woff2`, which the live phone demo and Studio keep using). To regenerate it with [fontTools](https://github.com/fonttools/fonttools):
```sh
pyftsubset InterVariable.ttf --output-file=inter-site.ttf --notdef-outline --name-IDs='*' \
  --unicodes='U+0020-007E,U+00A0-00AC,U+00AE-00FF,U+2013-2014,U+2018-201D,U+2022,U+2026,U+2039-203A,U+2192,U+2197' \
  --layout-features='calt,ccmp,kern,locl,mark,mkmk,tnum,case,cv02,cv03,cv04,cv11,ss03'
fonttools varLib.instancer inter-site.ttf wght=400:700 -o inter-site-400-700.ttf
fonttools ttLib.woff2 compress -o website/web/assets/inter.woff2 inter-site-400-700.ttf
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
