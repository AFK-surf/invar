# Invar Official Website (`website/`)

Static site generator and Wasm32 physics runtime for the official Invar website, written in pure Pion with zero Node.js/bundler build dependencies.

## Layout
- `website/src/main.pion` — pure-Pion static site generator (`invar_site`).
- `website/brand_rt/` — pure-Pion Wasm32 spring physics runtime (`brand_rt.wasm`), built with `pionc build --target wasm32 --release --emit-web-rt` (ABI v4).
- `website/phone_demo/` — pure-Pion interactive `packages/lg` iOS 27 demo app compiled reproducibly via `invar web build --pkg website/phone_demo --opt` and mounted inside the 1:1 Apple bezel.
- `website/web/` — HTML, CSS, WebGL2 sculpture renderer, and static assets (reusing `web/inter.woff2` and `LICENSES/*` from the repo root).

## Build
```sh
# 1. Build Wasm32 sculpture physics runtime + official ABI v4 JS runtime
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
