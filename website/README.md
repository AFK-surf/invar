# Invar Official Website (`website/`)

[invar.style](https://invar.style) is itself an Invar app: pure Pion compiled to wasm32 and drawn with WebGL2, the
same retained GPU pipeline as the native hosts. No DOM widgets: the HTML only loads the app.

## Layout
- `website/app/` — the site (`invar_site_app`): a floating `packages/lg` glass capsule over one full-height
  `lg::PageShell` scroll. Its first screen is a live GPU stage with no card round it, four scenes switched from the HUD
  at its lower right (`01 / 04 NOW PLAYING`): 01 obsidian silk lit by a prism (`ui::GpuPass::portable`, its
  highlights split into their colours at grazing angles) under a draggable floating `lg` lens whose index magnifies
  and splits what it lies over; 02 three live windows in `ui::perspective_3d`; 03 a 12×6 signal matrix (one node
  redrawn in ice blue, the whole-tree sweep in amber); 04 the pixel gates' 2× Metal frame comparison (its pictures
  fetched only once a scene shows them). The claim sits at its lower left in two tones. Then 01 the wall of ten shipped
  apps in double hairline frames (pictures and clips fetched only as they near the screen, clips played by the
  browser's own player in a native view, paused off screen) and 02 the agent handoff. Its `ui::Tester` suite lints the
  shader for every backend, audits both layouts in every scene with `lg::assert_apple_ui` and drives every control.
  (`shaders.pion`, `stage.pion`, `gallery.pion`)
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
`--wasm <app.wasm>` (or `--app-wasm`) takes the app's `.wasm` from elsewhere; `--shell-only` writes the page and its
media without the app (layout and copy checks). Deep links open a part or a scene: `?at=apps|handoff` (scrolled to), `?at=deck|signals|gates` (the stage's scenes 02 to 04),
`?lang=zh`.

Moving from the DOM site's bundler: `--wasm` now takes the site app's `.wasm` (it took `brand_rt.wasm`); `--web-rt` is
gone (the runtime comes with `--app-dir`, minified there); `--phone-dir` is gone (the live phone is part of the app's own
tree). `--studio-dir`, `--pion-url`, `--studio-url`, `--src` and `--shell-only` are as they were.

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
needs a new symbol. The code face is JetBrains Mono (`jetbrains-mono.woff2`, the page's face 3).
