# Invar Official Website (`website/`)

Static site generator and Wasm32 physics runtime for the official Invar website, written in pure Pion with zero Node.js/bundler build dependencies.

## Layout
- `website/src/main.pion` — pure-Pion static site generator (`invar_site`).
- `website/brand_rt/` — pure-Pion Wasm32 spring physics runtime (`brand_rt.wasm`), built with `pionc build --target wasm32 --release --emit-web-rt` (ABI v5).
- `website/phone_demo/` — pure-Pion interactive `packages/lg` iOS 27 demo app compiled reproducibly via `invar web build --pkg website/phone_demo --opt` and mounted inside the 1:1 Apple bezel.
- `website/web/` — HTML, CSS, WebGL2 sculpture renderer, and static assets (reusing `LICENSES/*` from the repo root).

## Build
```sh
# 1. Build Wasm32 sculpture physics runtime + official ABI v5 JS runtime
pionc build --target wasm32 --release --emit-web-rt website/brand_rt -o out/brand_rt.wasm

# 2. (Optional) Build the interactive packages/lg iPhone demo & WebGL2 Studio
python3 scripts/invar web build --pkg website/phone_demo --opt --out out/phone
python3 scripts/invar web build --pkg packages/lg_web --opt --out out/studio

# 3. Generate the complete static website bundle
pionc run website -- website/dist \
  --wasm out/brand_rt.wasm \
  --phone-dir out/phone \
  --studio-dir out/studio
```

To build only the static shell without compiling Wasm (for fast layout/copy checks):
```sh
pionc run website -- website/dist --shell-only
```

## Verify
```sh
sh website/run_e2e.sh pionc
```

## Fonts
`website/web/assets/inter.woff2` is a site-only subset of Inter 4.1 (`InterVariable.ttf`, `4.001;git-9221beed3`): Latin plus the `→` `↗` arrows the copy uses, only the OpenType features the stylesheet turns on, weight axis limited to 400–700 (41 KB instead of the 90 KB general-purpose `web/inter.woff2`, which the live phone demo and Studio keep using). To regenerate it with [fontTools](https://github.com/fonttools/fonttools):
```sh
pyftsubset InterVariable.ttf --output-file=inter-site.ttf --notdef-outline --name-IDs='*' \
  --unicodes='U+0020-007E,U+00A0-00AC,U+00AE-00FF,U+2013-2014,U+2018-201D,U+2022,U+2026,U+2039-203A,U+2192,U+2197' \
  --layout-features='calt,ccmp,kern,locl,mark,mkmk,tnum,case,cv02,cv03,cv04,cv11,ss03'
fonttools varLib.instancer inter-site.ttf wght=400:700 -o inter-site-400-700.ttf
fonttools ttLib.woff2 compress -o website/web/assets/inter.woff2 inter-site-400-700.ttf
```
A character outside that list falls back to the system font, so extend `--unicodes` when the copy needs a new symbol.
