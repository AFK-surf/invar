# Working on `AFK-surf/invar` (for agents)

Invar is a pure-Pion, fine-grained-Signals + retained-mode pure-node-tree cross-platform GPU UI framework (**zero MoonBit runtime, zero DOM widgets**), targeting six native/web hosts (59 packages across core layers, `editor`, `nav`, `code_field`, `terminal`, `player`, `media`, `figure`, `webpage`, `updater`, `textdiff`, `runfs`, `lg`, and automated UI craft audit gates including `corner_clearance_faults` + `InputTape` replay in `ui`):

- **macOS** — Apple Metal + CoreText (`packages/host/native/apple_*.m`, `mac_app.m`)
- **iOS** — Apple Metal + CoreText (`packages/host/native/apple_*.m`, `ios_app.m`, `ios_share.m`)
- **Android** — EGL / GLES3 + NDK / JNI + FramePacer (`packages/host/native/gles_render.h`, `android_host.c`, `packages/host/native/android/`)
- **Linux** — EGL / GLES3 + GTK4 + Pango/Cairo (`packages/host/native/gles_render.h`, `linux_*.c`)
- **Windows** — Direct3D 11 (`packages/host/native/win_render.cpp`, `win_*.c*`)
- **Web** — `wasm32` + WebGL2 (`packages/host_web`, `web/host.js`, `web/pion_host_bridge.mjs`)

This file holds rules only and stays under 16 KB, because every rules file a session touches is handed to its agent: templates live in `examples/`, platform notes beside their package (`packages/host/DESKTOP.md`), component references in `packages/lg/`. Never add inventories, progress or long code samples here.

---

## 1. Non-Negotiable Rules

### 1.1 Zero blocking IO on the render thread (`ui::Worker` + `ui::wake_now()` + `#render_thread`)
- The render thread owns `view::Tree`, `signals::Signal`, layout, and frame presentation. **Never run blocking IO (TCP/HTTP, filesystem, subprocesses, sleep, heavy CPU compute) or pass `World` on the render thread.**
- Always isolate IO/compute in a background OS thread using `ui::Worker::pair()` + `ui::WorkerCtx::run_loop()` + `worker.bind()` + `ui::wake_now()` (and mark render-thread view code with `#render_thread`).
- For `wasm32` and deterministic `ui::Tester` unit tests, use `ui::Worker::inline(handle_cmd)` so view and command logic are 100% shared without OS threads.

The dual-thread template is [`examples/worker_app/`](examples/worker_app/) (a complete runnable app): start from it.

### 1.2 Never hand-roll `Glass::liquid` in downstream app code
- Downstream application and business packages **MUST NEVER** call `paint::Glass::liquid(...)` directly.
- Liquid Glass in Invar is organized into two layers: `packages/glass` (the Liquid Glass primitive layer) and `packages/lg` (the high-level component & JSX facade).
- 100% of Liquid Glass UI must be built from `packages/lg` components. Before building any glass surface, control, toolbar, panel, menu, or overlay, look up the right component in [`packages/lg/CATALOG.md`](packages/lg/CATALOG.md) and read [`packages/lg/DESIGN.md`](packages/lg/DESIGN.md).
- Downstream repos must enforce two automated gates:
  1. Static grep gate: `grep -rn "Glass::liquid" src/` must return **0 hits** outside `invar/packages/lg` and `invar/packages/glass`.
  2. Runtime/layout test gate: every UI test suite must run `lg::assert_no_nested_glass(t, label="...")` (exported from `packages/lg/src/audit.pion`).
- Start a new screen from the closest reference recipe in [`packages/lg_pages/src/recipes.pion`](packages/lg_pages/src/recipes.pion): they use only `lg` defaults (no `radius=`, `pad=` or literal control heights) and are held to `lg::assert_apple_ui` in light and dark.

### 1.3 Upstream missing primitives to `AFK-surf/invar` first
- If `packages/lg` lacks a desktop size, variant, or reusable glass primitive, **add it to `AFK-surf/invar` (`packages/lg`) first** with full unit tests and offscreen verification. Never degrade or hand-roll a one-off glass surface in downstream business code.
- **Multi-style libraries & tree-scoped context (`ui::Context[T]`)**: external style libraries should propagate their own design tokens along subtrees with `ui::Context::new(default_fn, same?=...)` + `provide` / `provide_is` / `provide_by` + `get` / `try_get` (or `untracked` / `try_untracked` for intentional creation-time snapshots) rather than global theme singletons. Call `provide` on a container node before mounting its children or reading the context on that node (re-calling `provide` on the same live node updates in place; use `provide_by` or `View::show`/`pick` for conditional overrides). `packages/ui` and `ui::Tester::assert_ui_craft()` are 100% style-agnostic (zero `glass`/`lg` dependency; design-language rules such as concentric corners are opt-in `ui::AuditPolicy` switches, e.g. `with_concentric_corners()`); `packages/kit` stays a minimal default fallback layer.
- **Multi-window reactive isolation (`ui::WindowSlot[T]` / `ui::reactive_window_id()`)**: `ui::window_kept_ref` only swaps a module-level `Ref` on `as_window` frame/event switches — it is **NOT** swapped when a shared signal write in Window 0 re-evaluates a reactive closure belonging to Window 1. Never read a `window_kept_ref` inside reactive closures (`Live::By`, `show`, `pick`, `computed`, `effect`); for state scoped to a single window tree/builder allocate and capture a plain `signals::signal(...)`, and for module-level per-window reactive state use `ui::WindowSlot[T]` (`ui::WindowSlot::new(fn() { ... }, same?=...)`, backed by a per-window-instance `signals::Signal[T]`, synchronously evicted on window close/reset, with `slot.dispose()` for dynamically created slots) or tree-scoped `ui::Context[T]`.

### 1.4 Scrolling, Apple Scroll-Under Page Shell & Flex Container Rules
- **Default to `<lg::PageShell>` / `lg::page_shell_node` (and `<lg::SplitShell>` for two-column apps)** instead of a rigid `[header] / [scroll_box] / [footer]` three-box stack. `<lg::PageShell>` mounts a single **100%-height `ui::scroll_box`** with automatic top/bottom content insets so content glides directly underneath floating Liquid Glass top/bottom chrome — delivering genuine optical refraction with zero solid header backdrop and zero full-width hairline divider.
- **No bare text over content, no scroll-edge blur.** Bars made only of self-contained glass islands (`<lg::BackButton>`, channel pills, `<lg::BarPillGroup>`, `<lg::ComposerBar>`, `<lg::BottomTabs>`) get no blur veil, so crisp content refracts straight through the islands. Only bare `title` / `subtitle` text over the content turns on a compact full-height `smoothstep` fade (`liquid_scroll_edge_node`, `UIScrollEdgeEffect.soft`, `header_height + 22` = 66pt by default). Force it with `top_edge_blur=true/false`; a bottom bar carrying bare text opts in with `bottom_edge_blur=true` (`safe_bottom + bottom_height + 8`, 64pt with no safe area), in the `bottom` slot or hung by the page; nothing else mounts a bottom blur.
- The scroll-under page skeleton (`<lg::PageShell>` with trailing and bottom bars) is in [`packages/lg/CATALOG.md`](packages/lg/CATALOG.md) §00a (`invar docs PageShell`): start from it.

- **Low-level flex scrolling rule**: when building custom scroll containers with `ui::scroll_box`, `ui::scroll_row`, or `kit::scroll_area`, **every flex ancestor from `root` down to the scroller must bound its main-axis size** via `.fill()` (i.e. `.grow(1.0).shrink(1.0).basis(0.0).min_width(0.0).min_height(0.0)`) or an explicit `.height(h)` / `.width(w)`.
- **Four anti-patterns to avoid**:
  1. **Three-box opaque stack (`[solid header] / [scroll_box] / [solid footer]`)**: cuts off scrolled content before it can pass underneath floating glass chrome, destroying Liquid Glass refraction and leaving an outdated solid hairline divider. Use `<lg::PageShell>`.
  2. **Unbounded flex ancestor**: wrapping a scroller in `parent.box(...)` without `.fill()` or `.min_height(0.0)` lets the ancestor expand to full content height, leaving `reach == 0` (silent non-scrolling).
  3. **Calling `.scrolls(...)` on a container that already has sibling children**: mutating `parent` into a scroller after adding headers/footers breaks layout and clipping; always wrap the scrollable region in its own child box (`ui::scroll_box` / `View::scroll_box`).
  4. **Using `clips(true)` alone or raw `View::scrolls` without `bar` / `slop`**: clipping does not scroll, and raw `View::scrolls` without `bar=ui::tree_scroll_bar(), slop=ui::touch_slop()` drops scrollbars and touch-slop ergonomics; prefer `<lg::PageShell>` or `ui::scroll_box`.
- **Mandatory test gate**: every test suite of a UI built on `lg` must run `lg::assert_apple_ui(t, label="...")` (zero nested glass, content-layer glass limits, `t.scroll_faults().length() == 0`, and `t.assert_audit_with(lg::apple_audit_policy())`: `t.assert_ui_craft()` plus concentric corners). UIs of other style libraries run `t.assert_ui_craft()` or their own `ui::AuditPolicy`.

### 1.5 Keep all 4 GPU renderers in lockstep
- Any shader, optical transfer model (including 15-tap trimmed-mean temporal adaptive liquid glass and 9-tap small-sigma progressive blur), or instance-layout change in the GPU renderer **MUST** be updated simultaneously across all 4 backends:
  - `packages/host/native/apple_render.m` (macOS / iOS Metal)
  - `packages/host/native/gles_render.h` (Linux / Android EGL / GLES3)
  - `packages/host/native/win_render.cpp` (Windows D3D11)
  - `web/host.js` (Web WebGL2)

### 1.6 Offscreen GPU evidence for every UI change
- Any visible UI, optical, or motion change must be verified with same-size, same-data **before/after** offscreen renders via Invar's native Metal (`film::picture` / `film::film` on macOS) or Linux GLES3 offscreen pipeline.
- Never use browser or simulator screenshots/screen-recordings as UI verification evidence.

### 1.7 Clean branches & merge discipline
- Never push directly to `main`; commit on feature branches and verify all gates before merge.
- **Merges to `main` go one at a time, each cleared by the maintainer**: read [`MERGING.md`](MERGING.md) before you merge a pull request.

### 1.8 Desktop apps
- Before building or changing a desktop app window, its start, shaders, single-instance handling, global hotkeys or microphone capture, read [`packages/host/DESKTOP.md`](packages/host/DESKTOP.md) (`invar docs desktop`). Never add a program to `gl_setup()`; read `INVAR_ENV` / `debug.invar.*` flags only after `host::install()`.

### 1.9 Native Pion Packages (Zero `mbt2pion` Generation, Zero `mbt_compat`)
- All workspace packages in `AFK-surf/invar` are 100% hand-maintained native Pion packages. Legacy `// GENERATED BY mbt2pion` provenance headers, `src/mbt2pion_abi.json` sidecars, and `packages/mbt_compat` are completely retired and forbidden, as are machine-translation residue in `packages/` (`__mbt_*` identifiers, `// origin: <file>.mbt` provenance, `.mbt` file references, `mbt2pion` mentions, `INVAR-EXT` markers): `invar audit` enforces `INVAR_E011_FORBIDDEN_M2P_ARTIFACT`.
- Keep pure-Pion Layer-0/1 primitives (`packages/collections`, `packages/utf16`, `packages/halt`, `packages/dmath`, `packages/redacted`, `packages/causal`, `packages/machine`, `packages/signals`, `packages/headless_core`, `packages/color`, `packages/shader_source`, `packages/ui_context`, `packages/ui_svg`) in small standalone micro-packages to keep dependency graphs clean and maximize `pionc` CAS cache hits.

### 1.10 Reactive ergonomics
- **`into` vs reactive closures**: concrete `View::*` builder methods take bare values and `Signal` / `ReadSignal` / `Computed` / `DerivedSignal` / `Optimistic` directly (`.words(status)`); common `Option` props (`Double`, `Bool`, pairs, `Glass`, etc.) wrap a bare value in `Some` (`.width(360.0)`). Never write `view::Live::Is(...)` / `Is(Some(...))`. Derived values stay closures, `fn() { ... }` (through `Live::of_fn`) or `view::Live::By(fn() { ... })` (JSX `prop_by=>{ ... }`), which `invar audit --require-reactive` (E007–E010) checks; a closure for an `Option` target returns `Some(...)` / `None` itself (`fn() { Some(w.get()) }`): there is no `() -> T` auto-wrap.
- **Callbacks run untracked**: `on_press`, `on_key`, `on_focused_key`, `Worker::bind`, `EventQueue::drain`, `on_before_frame`, `on_rest`/`wake`, `when_active`, `on_reused`, `on_leaving` / `on_back_while` run inside `batch` + `untracked`: read with `.get()`, no `signals::untracked` wrapper; flip a `Bool` with `sig.toggle()`. View building, `show`/`pick`/`each` branches included, never calls bare `.get()` (`[STRICT_READ_UNTRACKED]`).
- **Focused shortcuts**: hang them on the control with `View::on_focused_key` / `on_focused_key_first`, never a global `on_key` that checks focus by hand.
- **No redundant discards**: write non-`Result` calls as plain statements (`worker.send(cmd)`, `root.gap(8.0)`); `let _ =` is only for dropping a `Result` or silencing an unused name.

---

## 2. Quick Checks, Unified `invar` CLI, Host Verification & Benchmarks

Install or run the unified CLI (`scripts/install.sh` puts `invar` on `PATH`, or invoke `python3 scripts/invar` directly). Set `PIONC=/path/to/pionc2` (with sibling `qbe` and `libpionrt.a`, or `PION_QBE` / `PION_RT_LIB` exported).

```sh
# Unified invar CLI (JSON output for agent automation)
bash scripts/install.sh                            # install `invar` CLI shim
invar doctor --json                                # verify pionc2, qbe, libpionrt.a, host deps
invar audit --json                                 # static gates (zero Glass::liquid outside packages/lg, etc.)
invar check --json                                 # type-check workspace in one shot (pass --fmt, --pkg, -j/--jobs)
invar test --json                                  # run deduplicated workspace unit tests in parallel (--pkg defaults to --only-pkg; pass --with-deps or -j/--jobs)
invar new my_app --template jsx-app                # scaffold a new Pion-JSX + ui::Worker app
invar web build|dev|check                          # build/serve/verify wasm32 showcase & JS bridge
invar docs [topic|Symbol|search <words>] --json    # look up rules/desktop/design/catalog/cli/packages and pub symbols (file:line + signature + ///)
invar shot / invar diff / invar compare            # deterministic offscreen PNG render, pixel diff & ROI side-by-side compare
invar shot --all --out <dir> --json                # build once, render every preset into <dir>/<preset>/ (default --scale 3)
invar host-check                                   # native iOS Metal / Linux EGL+GLES3 host gates
invar bench                                        # unified CPU + GPU + wasm32 benchmark suite

# Direct pionc2 commands (single-package fast loop)
$PIONC check examples/jsx_app
$PIONC test examples/jsx_app
$PIONC build --release --target wasm32 packages/lg_web

# Native host compilation & symbol gates
bash scripts/check-ios-host.sh                     # macOS: compiles all 13 iOS Metal host sources -> libinvar_host_ios.a
python3 scripts/fetch-android-compile-jars.py      # download & double-SHA-256 verify locked AndroidX/Media3 compile jars (~4.8 MB)
bash scripts/check-android-host.sh [--static-only|--ci] [--require-aars] # Android host gate (INVAR_ANDROID_JARS_DIR overrides jar cache)
PIONC=$PIONC bash scripts/check-linux-host.sh      # Linux: compiles all 11 EGL/GLES3+GTK4 host sources + llvmpipe host test

# Unified Layer-1 CPU + Layer-2 GPU + wasm32 benchmark suite
PIONC=$PIONC bash scripts/bench.sh [--out bench.json] [--compare baseline.json] [--cpu-only] [--filter <substr>]
```

> **Offscreen rendering (`packages/film`)**: `film::picture` and `film::film` support both **macOS Apple Metal** and **Linux EGL/GLES3** (including headless Mesa `llvmpipe`). Offscreen mode does not mount OS `NativeView` (`site` / `page` / `video`, e.g. `WKWebView` / `WebKitGTK` / `WebView2`) views; pages with embedded WebViews or OS video layers require real-window recording.

---

## 3. Key References

- [`README.md`](README.md) — 59-package architecture overview, unified `invar` CLI, and 6-platform host matrix.
- [`packages/lg/DESIGN.md`](packages/lg/DESIGN.md) — The 5 optical and architectural laws of Invar Liquid Glass.
- [`packages/lg/CATALOG.md`](packages/lg/CATALOG.md) — One-page quick-reference catalog of all `lg::*` components and audit gates.
- [`examples/jsx_app/`](examples/jsx_app/) — Recommended Pion-JSX + Leading-Dot `.Enum` + `ui::Worker` + `packages/lg` showcase app.
- [`examples/worker_app/`](examples/worker_app/) — Classic builder-API dual-thread Invar app using `ui::Worker` and `packages/lg`.
