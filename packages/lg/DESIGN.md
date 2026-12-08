# `Invar · Liquid Glass` Design Specification

This specification defines the visual and architectural laws for `packages/lg` (40+ components on Invar's iOS 26/27 & macOS Tahoe `paint::Glass::liquid` optical model). Every component in `packages/lg/src` and every exhibition page in `packages/lg_pages/src` must uphold all five laws.

---

## Law 1 — Two-Layer Apple Architecture: Solid Content Layer vs. Floating Liquid Glass Chrome

Following Apple's iOS 26/27 & macOS Tahoe Human Interface Guidelines, every screen is strictly separated into **two distinct layers**: a calm, high-contrast **Solid Content Layer** underneath, and a lightweight **Floating Liquid Glass Chrome Layer** above it. Liquid Glass is a functional floating material — never a wallpaper or a content box, and never glass stacked on glass.

### 1. Solid Content Layer (Zero `paint::Glass::liquid` — Mandatory for Page Content)
All primary reading surfaces and structured page content **MUST NOT** use `paint::Glass::liquid`. Use the unified semantic palette `lg::surface()` (`packages/lg/src/surface_tokens.pion`) and zero-glass content components:

- **Forbidden for `Glass::liquid`**:
  - Page backgrounds / canvases (`surface().canvas`, `surface().grouped_bg`, `surface().sidebar`)
  - Message feeds, timelines, document bodies, and reading panes
  - Grouped lists, settings rows, and disclosure sections (`liquid_list_node` / `liquid_disclosure_node` default to `glass=false`)
  - Content cards, dashboards, and form containers (`surface_card_node` / `<lg::SurfaceCard>`, `surface_section_node` / `<lg::SurfaceSection>`, `liquid_panel_node` / `<lg::Panel>` default `floating=false`, `liquid_card_node` / `<lg::Card>` default `floating=false`)
  - Code blocks and monospace viewports (`surface_code_block_node` / `<lg::CodeBlock>` with `ui::scroll_row` horizontal scroll so long lines never clip on 320pt narrow viewports)
- **Inner elements inside floating glass**:
  - `liquid_button_node(..., flat=true)` / `flat=true, ghost=true`, `liquid_toolbar_divider`, `liquid_control_item_node`, `liquid_checkbox_node`, `liquid_radio_group_node`, `liquid_badge_node`, `liquid_count_badge_node`, `liquid_progress_bar_node`, `liquid_progress_ring_node`, and `liquid_list_node(..., flat=true)` inside sheets/drawers.

### 2. Floating Liquid Glass Chrome Layer (Single-Layer `paint::Glass::liquid`)
Reserve single-layer `paint::Glass::liquid` exclusively for floating navigation, floating controls, transient overlays, and active optical lenses:

- **Standard Apple App Shells & Chrome (Start Here)**:
  - `page_shell_node` / `<lg::PageShell>`: full-height (100%) `ui::scroll_box` over a solid canvas with automatic top/bottom content insets, and floating top/bottom slots — guaranteeing scrolled content glides underneath floating glass chrome. **No bare text over content, no scroll-edge blur**: bars made only of self-contained glass islands (`<lg::BackButton>`, channel pills, `<lg::BarPillGroup>`, `<lg::ComposerBar>`, `<lg::BottomTabs>`) get no blur veil, so crisp content refracts straight through the islands. Only when bare `title` / `subtitle` text sits over the content does the shell mount a compact full-height `smoothstep` fade (`liquid_scroll_edge_node`, `UIScrollEdgeEffect.soft`) of `header_height + 22` (66pt by default); `top_edge_blur` overrides the choice, and `bottom_edge_blur=true` opts into a `bottom_height + 8` (64pt) bottom fade for a bottom bar that carries bare text. A bottom bar whose height changes passes `bottom_inset_by` (`() -> Double`), which wins over `bottom_inset` and updates the scroll content's bottom inset live. Without a bottom fade, the 36pt seam under the bottom bar is fully opaque and never takes the pointer (`points=false`), so rows cut short under it are covered rather than counted as undersized targets, while the wheel and text selection beside the bar still reach the content.
  - `split_shell_node` / `<lg::SplitShell>`: responsive two-column `NavigationSplitView` (`>= 760pt` fixed solid sidebar + `0.5pt` hairline + `.fill()` detail; `< 760pt` full-screen sidebar/detail switch).
  - `composer_bar_node` / `<lg::ComposerBar>`: Apple Messages-grade single-layer adaptive floating glass composer (`min_height=44`, `r=22`, flat circular leading icons, borderless transparent `ui::field`, `34pt` circular `ArrowUp` send button with `36pt` hit area).
  - `liquid_back_button_node` / `<lg::BackButton>` + `icon_node` / `<lg::Icon>` (`31+` pure-vector `paint::shape_of` icons, zero emoji/Unicode font dependency).
- **Floating navigation chrome**:
  - `liquid_nav_bar_node` (transparent layout chrome `glass=false` hosting floating glass islands in `leading`/`trailing`), `liquid_bar_pill_group_node`, `liquid_bottom_tabs_node`, `liquid_collapsible_tabs_node`, `liquid_search_bar_node`, `liquid_search_morph_node`.
- **Anti-Pattern Red Lines (Strictly Forbidden)**:
  1. **No solid top-bar backdrop or full-width horizontal divider** cutting off the scroll viewport (use `<lg::PageShell>`; blur the scroll edge only behind bare text, never behind glass-island-only bars).
  2. **No plain-text top-bar capsules** like `"Back"` or `"Search"` (use `<lg::BackButton>` and `<lg::BarPillGroup>` with `<lg::Icon>`).
  3. **No box-in-box composer bars** or rectangular `"Send"` text buttons (use `<lg::ComposerBar>`).
  4. **No three-box opaque stack (`[header] / [scroll_box] / [footer]`)** that prevents content from scrolling beneath floating Liquid Glass chrome.
- **Floating toolbars & controls & automatic `SurfaceContext` material adaptation**:
  - `liquid_toolbar_node`, `liquid_button_node`, `liquid_icon_button_node`, `liquid_button_group_node`, `liquid_segmented_node`, `liquid_stepper_node`, `liquid_chip_node`, `liquid_select_node`, `liquid_text_field_node`.
  - Every Content Layer container (`surface_card_node`, `liquid_list_node`, `page_shell_node` scrolling body, `liquid_panel_node`, `liquid_disclosure_node`) and every Glass Overlay container (`liquid_sheet_node`, `liquid_action_sheet_node`, `liquid_drawer_node`, `liquid_dialog_shell_node`, `liquid_dialog_node`, `liquid_popover_node`, `liquid_panel_shell_node`, `liquid_toolbar_node`, `liquid_bar_pill_group_node`, `liquid_pill_group_node`, `lg_edit_bar`) automatically lends `SurfaceContext::Content` down the view tree via `view::Lent` (zero extra nodes, zero signal overhead).
  - Controls inside `SurfaceContext::Content` (`Button`, `Chip` including removable `on_remove`, `Stepper`, `Segmented`, `Select`, `TextField`) automatically resolve to unified Apple Content Layer solid surfaces (`ctrl_flat_fill` / `ctrl_flat_edge` / `ctrl_recessed_fill` / `ctrl_recessed_edge` / `ctrl_flat_selected_fill` = `surface().accent`) with zero Liquid Glass — no need to manually pass `flat=true` everywhere. Floating top/bottom chrome slots in `PageShell` (`leading`, `trailing`, `bottom`) lend `SurfaceContext::Floating` so floating islands automatically retain Liquid Glass. Passing explicit `flat=true` or `flat=false` always overrides context.
- **Floating overlays & inspectors**:
  - `liquid_menu_node`, `liquid_menu_panel_node`, `liquid_menu_button_node`, `liquid_select_node`, `liquid_popover_node`, `liquid_tooltip_node`, `liquid_sheet_node`, `liquid_action_sheet_node`, `liquid_drawer_node`, `liquid_dialog_node`, `liquid_toast_node`, plus opt-in floating inspectors (`liquid_panel_node(..., floating=true)`) and Control Center tiles (`liquid_control_tile_node`, `liquid_card_node(..., floating=true)`).
- **Refractive interaction lenses & optical physics**:
  - `liquid_toggle_node` (lens on press), `liquid_slider_node` (lens on press), `lg_glass_lift_surface` (continuous flat-to-glass elevation), `liquid_adaptive_surface_node`, `liquid_magnifier_node`, `liquid_progressive_blur_node`, `liquid_merge_node`.

---

## Law 2 — Hard Zero Glass-on-Glass & Content-Coverage Invariant

At rest (non-dragged steady state):
1. **Zero glass overlap/nesting**: No two drawn `paint::Glass::liquid` (`kind == 6`) rectangles may overlap or nest (`overlap_area > 1.0 pt²` beyond `0.5 pt` edge tolerance).
2. **Zero content-layer glass misuse**: In non-modal scenes (`allow_large_overlay=false`), total `kind == 6` Liquid Glass coverage must not exceed `45%` of the viewport (`max_glass_coverage=0.45`), and no single glass rectangle may exceed both `65%` viewport width and `55%` viewport height.

- **Allowed exceptions**:
  1. **Transient modal/anchored overlays** (`Sheet`, `Dialog`, `ActionSheet`, `Menu`, `Popover`, `Tooltip`, `Drawer`) floating temporarily above the scene — pass `allow_large_overlay=true` when auditing full-screen modal viewports, and ensure **zero child `paint::Glass::liquid` rectangles exist inside the overlay panel itself**.
  2. **Intentional capillary fusion pairs** (`LiquidMerge` bonded droplet + capsule, which share a smooth-min merge pass).
  3. **Active press/drag loupe transitions** (`p > 0.001` while a finger holds `liquid_segmented_node` or `liquid_bottom_tabs_node`).
- **Enforcement**: Automated `lg::audit_glass`, `lg::assert_no_nested_glass`, and one-stop `lg::assert_apple_ui` gates exported from `packages/lg/src/audit.pion`.

---

## Law 3 — Corner Grammar (controls are capsules, containers have three corners)

A shape follows from what a thing **is**, never from where it stands:

| # | Role | Shape | Rule |
|---|---|---|---|
| R1 | **Control**: Button, IconButton, Segmented, Toggle, Slider, Stepper, Chip, Badge, Select, **one-line input (TextField, SearchBar)**, **a row's selected / hover / pressed highlight**, tab lens, tooltip | **capsule** | `r = h_min / 2`, `h_min` its one-line height; kept as content grows it (a multi-line input, a subtitled row) |
| R2 | **Container**: Drawer, Sheet, Dialog, Popover, Menu, Panel, ActionSheet, Toast, SurfaceCard, grouped card, Disclosure, CodeBlock | **three corners** | `r_overlay = 28` (drawer, sheet, dialog, popover, floating panel, action sheet, default `SurfaceCard` / `SurfaceSection` / content `Panel` with `12pt` control track so `12 + 16 == 28` is exact concentric), `r_card = 20` (grouped list `pad=0`, menu `pad=4`, disclosure `pad=4`, toast, compact `pad < 12` card/panel), `r_block = 12` (code block, media) |
| R3 | **Nested block** (a grounded block inside a container) | concentric | `r = max(R - pad, 12)` (`surface_card_node` / a carded list / a colour field nested in a surface take it by themselves) |
| R4 | **In a container's corner** (the only thing the gate checks) | floor, not equation | a capsule `R - pad <= r <= R` (rounder than concentric is fine, squarer is not); a block `r = max(R - pad, 12)` |
| R5 | **No card inside a card** | — | inside a surface a list is borderless, its rows' highlights capsules (R1) |

- **Tokens**: `lg::r_overlay`, `lg::r_card`, `lg::r_block`, `lg::row_radius` (a list row's capsule, 20), `lg::card_control_pad` (12), `lg::card_content_inset` (8), `lg::card_content_pad_x` (20), `lg::card_content_pad_y` (16), `lg::overlay_text_inset` (8). `r_sheet` / `r_panel` / `r_row` / `r_chip` remain as deprecated aliases (28 / 28 / 20 / 16).
- **Dual-track horizontal card & overlay margins (content inset wider than controls, exact computed concentric corners)**: standard controls have fixed height and capsule radius (`button_h = 32pt` -> `r = 16pt`; `Toggle = 28pt` -> `r = 14pt`; borderless `List` rows `40pt` -> `r = 20pt`), so `surface_card_node` / `<lg::SurfaceCard>`, `surface_section_node` / `<lg::SurfaceSection>`, and content `liquid_panel_node` (`floating=false`) derive their outer corner radius directly via `lg::card_radius_for(ctrl_pad) == paint::concentric_out(button_h / 2.0, ctrl_pad)` (`ctrl_pad + 16pt`, defaulting to `12 + 16 == 28pt`; edge-to-edge `ctrl_pad <= 0` stays `r_card = 20pt`). Controls sit on the outer **control track** (`card_control_pad = 12pt`, `12 + 16 == 28pt` exact concentric; `28pt` `Toggle` in card/row `trailing` automatically offsets by `track_r - h / 2 = 2pt` to `14pt`, `14 + 14 == 28pt` exact concentric; borderless `40pt` `List` rows automatically sit at `max(8, R - 20) == 8pt` with `12pt` inner padding so `8 + 20 == 28pt` exact concentric and `8 + 12 == 20pt` flush with bare content). Bare content (status dots, titles, copy, KPI metrics, charts, progress bars, table text) stands **`card_content_inset = 8pt` further in horizontally** (**`20pt`** from left/right edges). When a direct-child `CardRow`, `CardControls`, or borderless `List` is the card's first or last child, `surface_card_node` automatically tightens top/bottom padding to that child's concentric outer inset (`12pt` / `8pt`) so top and bottom corners stay symmetric and exact concentric with zero manual caller overrides. `card_content_inset_in(parent)` matches only direct children of the card node itself so nested containers (`Row`, `Col`, `Disclosure`, etc.) never inherit negative bleed; passing an explicit `pad=` overrides uniform outer padding (deriving `card_radius_for(pad)` unless `radius=` is also given) and resets `card_content_inset_in` to `0.0` unless `content_inset=` is also given.
- **Component values**: every standard control is **32pt tall, a 16 capsule** (Button, TextField, SearchBar, Select, Stepper, Segmented, Chip, menu item, close button); compact indicators keep their own capsule (Badge 20, CountBadge 18, Toggle 28, an inline Copy 24). Drawer / Sheet / Dialog / Popover `28` (controls 12 in, `28 - 12 == 16`: the 32pt buttons and close button exactly concentric; bare words and title blocks 20 in, as a dialog's and a sheet's: inside a popover or a floating panel, whose own inset is 12, they take `lg::overlay_text_inset` (8) more); ActionSheet `28`, pad 8, items 40pt capsules (`20 == 28 - 8`); Menu `20`, pad 4, items 32pt capsules (`16 == 20 - 4`); Toolbar 38, pad 3 (`19 - 3 == 16`); BarPillGroup 36, pad 2 (`18 - 2 == 16`); Disclosure `20`, pad 4, header a capsule; grouped list on a page `20`, **pad 0**, rows edge to edge (first row the card's top corners, last its foot's, a one-row group a 40pt capsule, separators from the words' start); Toast `20`; default SurfaceCard / SurfaceSection / content Panel `28` (dual-track `20pt` content / `12pt` controls -> `12 + 16 == 28` exact concentric; `SurfaceSection` defaults `pad_y=12pt` for concentric control rows, `SurfaceCard` defaults `pad_y=16pt` tightening to `12pt` top/bottom when `trailing`/`footer` sit in those corners; compact `pad < 12` cards take `20`), floating Panel `28` pad 12; compact sheet follows the screen corner (`max(window_corner - inset, 28)`). The ladder steps by 8 (28 / 20 / 12), the control's 16 sitting exactly 12 in from 28 and 4 in from 20.
- **Enclosing surfaces lend their inner corner**: drawers, sheets, action sheets, dialog shells, popovers, panels, surface cards and disclosure bodies call `lend_enclosed(v, radius, inset)` (riding on `View::corner_scope`, the tree's container-relative corner); content reads `lg::enclosed_radius_in(parent)` for R3 and R5. A page's own canvas (`page_shell_node`'s scrolling body) lends none.
- **The overlay inset is fixed at 12** so every 32pt control in an overlay's corner follows its 28 (`28 - 12 == 16`). Words are given room by indenting the words (`lg::overlay_text_inset`, 12 + 8 == 20 from the edge; a 28pt switch at a corner stands 14 in), never by widening the overlay's inset, which would push its corner controls off concentric.
- **Hairlines**: separators and every resting edge are `hairline_w = 0.5` in `surface().separator` ink; a recessed field (TextField and SearchBar alike, flat by themselves inside a surface) is a soft fill with a faint 0.5pt edge and the focus ring on focus. Sheets default to 380 wide, menus to 212–280.
- **The gate**: `lg::ui_theme()` carries `lg::corner_ladder = [28, 20, 12]`. Every frame a `ui::Tester` draws under it is held to R4 (`ui::Tester::corner_faults`); a container off the three corners with something in its corner fails too, unless its corner is derived (it follows the corner it stands in). Run lg scenes in tests under `theme=lg::ui_theme` (`lg::assert_apple_ui` then checks the same grammar).

---

## Law 4 — Optical Restraint & Contrast

- **Semantic Content Layer palette (`lg::surface_in(v)` / `lg::surface()`) & tree-scoped appearance (`lg::dark_ctx()`)**: Light (`canvas #F5F5F7`, `grouped_bg #F2F2F7`, `card #FFFFFF`, `ink #1C1C1E`, `separator 8% black`) and Dark (`canvas #0B0C0E`, `grouped_bg #000000`, `card #1C1C1E`, `ink #F5F5F7`, `separator 10% white`) automatically resolve from the nearest tree-scoped `lg::provide_dark` / `lg::provide_dark_by` / `lg::theme_node` / `<lg::Theme>` provider (bridging anchored Portals via `View::show_scoped` / `inherit_context_from`), falling back to global `lg::set_dark()` / window theme when unprovided. Downstream custom nodes should prefer `lg::is_dark_in(v)`, `lg::colors_in(v)`, and `lg::surface_in(v)` so they participate seamlessly in side-by-side Light/Dark subtrees. On mobile hosts (iOS / Android), system-bar icon contrast and safe-area grounds resolve in priority order `explicit hostapi::set_dark` → saved `invar.theme_pref` (`"dark"`/`"light"`) → live OS dark mode, updating automatically on runtime system theme switches until `hostapi::set_dark` is called; Windows DWM title bars likewise follow OS dark mode until `hostapi::set_dark` is called, while macOS/Linux window title bars inherit AppKit/GTK system appearance until overridden. Because `hostapi::set_dark(Bool)` installs a process-wide explicit override with no clear API, apps with an in-app Light / Dark / System switcher should continue calling `hostapi::set_dark(is_dark)` whenever the effective theme changes (including when switching back to System).
- **Symmetric light/dark glass density ladder**: Regular floating controls and capsules use `0x20202067L` (dark) / `0xFDFCFD67L` (light) with `blur = 1.2pt` (keeping 2x/3x screens on full-resolution blur level `k = 0`); unified floating overlays (`lg_panel_glass`, `lg_sheet_glass`, `lg_drawer_glass`, `liquid_dialog_node`) use `0x20202080L` (dark) / `0xFDFCFD80L` (light) with `blur = 14.0pt` and `chroma = 0.0`, while `lg_toast_glass` uses `0x80` at `blur = 12.0pt` and expanded sheets morph smoothly up to `0xDC`.
- **Contrast**: All foreground text and icons maintain **WCAG >= 4.5:1** contrast against both Content Layer surfaces and glass `solid` fallbacks in Light and Dark modes.
- **Zero hidden glass instances at rest**: Controls that reveal a clear refractive loupe only while pressed/dragged (`liquid_segmented_node`, `liquid_bottom_tabs_node`, `liquid_toggle_node`, `liquid_slider_node`) must return `None` from `.glass(...)` whenever `p <= 0.001`. Never submit `alpha == 0` glass passes to the GPU.
- **No `outside=false` shadows under glass & 3-tier outside shadow ladder**: Shadows beneath `paint::Glass::liquid` render outside the SDF contour (`shadow_outside(view::Live::Is(true))`) so they never darken the refracted interior, following a unified 3-tier theme-adaptive ladder:
  1. Compact top/bottom bar pills (`lg_bar_pill_shadow`): Light `(4.0, 1.5, 0x00000012L)` / Dark `(6.0, 2.0, 0x00000040L)`.
  2. Floating glass controls (`glass_control_shadow`, also `shadow_default` in Light): Light `(5.0, 2.0, 0x00000010L)` / Dark `(6.0, 2.0, 0x00000038L)`.
  3. Floating glass overlays (`glass_overlay_shadow` — `Popover`, `Menu`, `Panel`, `Sheet`, `Drawer`, `Dialog`, `Toast`, `Tooltip`, `Toolbar`): Light `(8.0, 4.0, 0x00000014L)` / Dark `(8.0, 4.0, 0x00000042L)`.

---

## Law 5 — Closed-Form Motion & `headless::` Semantics

- **Closed-form springs**: All motion (`lg::DampedDrag`, `lg::InteractiveHighlight`, `motion::NodeWay`, `motion::overlay_presence`, `motion::hover_fade`) is computed purely from cause moment and elapsed time — never frame counters or tick loops — guaranteeing byte-identical trajectories at **60, 120, 24, and 7 fps**.
- **Headless semantics**: Every interactive component is built on `packages/headless` (`headless::button`, `headless::toggle`, `headless::slider`, `headless::radio_group`, `headless::dialog`, `headless::Popover`, `headless::menu`, `headless::disclosure`, `headless::progress`, `ui::Field`). Touch/drag interactions use `view::View::gesture`, never `on_drag` on headless nodes.
