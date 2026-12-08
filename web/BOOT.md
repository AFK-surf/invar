# Invar Web Boot & Splash Screen Customization

`invar web build`, `invar web dev`, and `invar web check` ship with a zero-dependency, light/dark-adaptive boot shell (`web/index.html`) designed for fast cold starts first:

- **Zero-overhead streaming startup**: `<link rel="preload">` + `<link rel="modulepreload">` warm WASM, font, and JS modules together while `WebAssembly.instantiateStreaming` runs natively on V8's streaming pipe with zero JS stream wrapper overhead (and `fontMetrics` caching trims Frame 1 text layout).
- **Zero-flash reveal threshold**: the loading indicator stays hidden for `--boot-delay-ms` (default `180ms`) and removes `#boot` immediately with zero fade delay if Frame 1 paints before the reveal threshold, so fast cold starts paint the first GPU frame directly with no loading screen flash or overlay latency.
- **Polished fallback & error state**: when startup exceeds the delay threshold (slow network / cold shader compile), it reveals an adaptive boot surface reflecting `--title`, dissolves smoothly on the first rendered frame (`220ms`, `pointer-events: none`), respects `prefers-reduced-motion`, and presents a clean reloadable error state on failure.

Downstream applications can customize the boot screen at two levels without post-processing `dist/index.html`.

## Tier 1 — Declarative Brand & Theme (`web/boot.json` + CLI Flags)

Place `web/boot.json` inside your application package directory (next to `pion.toml`), or pass `--boot-config <path>`. CLI flags override `boot.json` fields.

```json
{
  "title": "My App",
  "subtitle": "Workspace",
  "icon": "./icon.svg",
  "accent": "#2563EB",
  "bgLight": "#FFFFFF",
  "bgDark": "#0B0D12",
  "loadingText": "Loading",
  "startingText": "Starting…",
  "errorTitle": "Failed to load",
  "retryText": "Reload"
}
```

### Supported `boot.json` fields
| Field | CLI Override | Purpose |
|---|---|---|
| `title` | `--title` | `<title>`, `<meta name="description">`, and boot screen heading (`#boot-t`) |
| `bootTitle` | `--title` | Optional separate boot screen heading when `<title>` includes a tagline |
| `subtitle` | `--boot-subtitle` | Optional muted line below the heading (`#boot-sub`) |
| `icon` | `--boot-icon` | Relative path inside the package (or any path via CLI) to `.svg`, `.png`, `.webp`, `.ico`, `.jpg`, or `.jpeg`; copied into output as `boot-icon.<ext>` and wired into `#boot-m` + `<link rel="icon">` |
| `accent` / `accentLight` / `accentDark` | `--boot-accent` | Progress bar fill & focus outline CSS color |
| `bgLight` / `bgDark` | `--boot-bg-light` / `--boot-bg-dark` | Canvas & boot backdrop colors (match your app's first-frame background to avoid any flash on dissolve) |
| `showDelayMs` | `--boot-delay-ms` | Delay in ms (`0..5000`, default `180`) before revealing the loading indicator so fast loads never flash a loading screen |
| `fgLight` / `fgDark` | — | Primary text CSS color override |
| `loadingText` / `startingText` / `errorTitle` / `retryText` / `noscriptText` | — | Custom stage & error copy (e.g. localization) |

All text values are HTML-escaped and all CSS color values are validated against a strict safe color syntax.

## Tier 2 — Full Custom HTML Template & Lifecycle Hooks

For completely bespoke splash layouts, place a custom `web/index.html` inside your package directory or pass `--html <path>`.

`invar web build` performs a single-pass substitution of explicit placeholders only (leaving bespoke SEO `<meta>`, nested `#boot-t` markup, and custom `<noscript>` untouched):
- `{{TITLE}}` (or `<title>...</title>` once when `{{TITLE}}` is absent)
- `{{BOOT_TITLE}}`
- `{{BOOT_ICON}}`
- `{{WASM_URL}}` / `./lg_web.wasm` -> `./<pkg>.wasm`

### Runtime Lifecycle Contract (`window.__invarBoot` / `invar:boot`)
The default boot script emits structured progress events on `window` via both `window.__invarBoot?.(detail)` and `window.addEventListener("invar:boot", e => e.detail)`:

- `{ phase: "fetch", loaded: 0, total: 0, progress: null }` (WASM streaming fetch + `inter.woff2` prefetch started)
- `{ phase: "start", loaded, total, progress: 1 }` (WASM compiled & `main()` starting WebGL2 shaders; `loaded`/`total` reflect the `Content-Length` header and may be `0` when omitted or compressed)
- `{ phase: "ready", firstFrameMs, navToFirstFrameMs }` (first GPU frame painted; `window.__invarReady === true`)
- `{ phase: "error", message, error }` (boot or pre-first-frame runtime error; `window.__bootError` populated)
