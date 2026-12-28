# `packages/lg` Component Catalog (一页纸速查目录)

> **铁律**：
> 1. **全高滚动穿透页面壳优先**：建任何页面直接用 `<lg::PageShell>` / `<lg::SplitShell>` + `<lg::BackButton>` + `<lg::BarPillGroup>` + `<lg::Icon>` + `<lg::ComposerBar>`；**严禁手写三段式实色死盒（`[实色顶栏] / [scroll_box] / [实色底栏]`）、严禁实色顶栏横贯分割线、严禁纯文字顶栏胶囊（如 `"Back"`）、严禁框套框输入栏**！
> 2. **内容层零玻璃**：页面底色、消息流、列表、内容卡片、表单与代码块**一律使用 Content Surfaces（实色纸面 `lg::surface()` / `SurfaceCard` / `SurfaceSection` / `CodeBlock`）**，严禁对页面内容套 `Glass::liquid`。内容层卡片中的 Switch / Slider / Segmented 遵循原生 iOS 规则：静止态为实色控件，按住拖动时呈现瞬时清澈液滴透镜（在 `glass_solid` / `reduced_motion` 下回退无透镜）。
> 3. **悬浮层单层玻璃**：下游业务代码严禁直接调用 `paint::Glass::liquid(...)`，所有悬浮导航、工具栏、弹层与交互控件必须 100% 从本目录选用 `lg::*` 组件，并在单测中调用 `lg::assert_apple_ui(t, label="...")`。
> 4. **示例写法**：`View::*` 链式方法经 `into` 直接收裸值、`Some(...)`、`Signal` / `Computed` 或 `fn() { ... }` 闭包（`.width(360.0)`、`.words(status)`、`.ink(fn() { lg::surface_in(v).ink })`），不写 `view::Live::Is(...)`；非 `Result` 返回值直接作语句，不写 `let _ =`；焦点内快捷键挂在控件节点 `View::on_focused_key` / `on_focused_key_first` 上，不在全局 `on_key` 里手判焦点。

> 5. **先抄实战样例**：[`packages/lg_pages/src/recipes.pion`](../lg_pages/src/recipes.pion) 是 7 个只用 `lg` 默认参数搭成的真实界面（侧栏浮岛 Drawer、设置页、分享 Popover、表单 Sheet、Menu + Select + Dialog、双栏工作台、仪表盘双轨卡片 Dashboard Cards），由 `recipes_test.pion` 在浅/深色下跑 `assert_apple_ui` 守住。新界面先从最接近的样例改起，不手写 `radius=` / `pad=` / 控件高度。

---

## Standard Apple App Shells, Vector Icons & Composer (Start Here)

### 00a. `lg::page_shell_node` / `<lg::PageShell>`
- **适用场景**：全高（100%）滚动穿透式苹果页面壳：干净实色底面（`surface().canvas` / `grouped_bg`）+ 唯一全高 `ui::scroll_box`（自动加 `top_inset` / `bottom_inset`）+ 悬浮顶/底槽（`leading` / `title` / `subtitle` / `trailing` / `bottom`）。零实色顶栏、零横贯硬分割线，内容滚动直接穿过玻璃岛下方产生真实折射。
- **无裸文字不加卷边模糊**：顶/底栏只有自包含玻璃岛（`<lg::BackButton>`、频道胶囊、`<lg::BarPillGroup>`、`<lg::ComposerBar>`、`<lg::BottomTabs>`）时默认零模糊，清晰内容直接穿过玻璃岛折射；只有裸露 `title` / `subtitle` 文字压在内容上时，顶部才自动挂紧凑的全高 `smoothstep` 渐隐（`liquid_scroll_edge_node`，高 `header_height + 22`，默认 66pt）。`top_edge_blur=true/false` 可强制开关；底栏带裸文字时传 `bottom_edge_blur=true`，挂 `safe_bottom + bottom_height + 8`（无安全区时 64pt）的底部渐隐，底栏放在 `bottom` 槽里或由页面自己挂都认；不传就没有任何底部模糊，`safe_bottom` / `bottom_inset` 只给页面自挂的底栏留位也一样。
- **动态底栏高度**：底栏高度会变（多行输入、展开的工具条）时传 `bottom_inset_by=fn() { ... }`（`() -> Double`），滚区底部 inset 随信号实时更新，优先于静态 `bottom_inset`。
- **不滚动的全高定界壳**：主从双栏等「各列自己滚」的工作台传 `scrollable=false`：第一层换成不滚动的全高定界容器（同样的顶/底 inset，内层 `.fill()` 且借出 `SurfaceContext::Content`），body 里每列 `.fill()` + 各自 `ui::scroll_box` 即拿到顶底栏之间的精确剩余高度，不再外层套滚、不写 `window_h - 魔法数`。此时 `scroll` 不用，`large_title` 不折叠（顶栏标题常显）。
- **贴底封底**：无底部渐隐时，底栏下方 36pt 封底（18pt 渐隐 + 实色）为不透明实色、不接收指针（`points=false`），被它盖住的半截行不计入热区检查，底栏旁的滚轮与选区照常落到列表。
- **骨架（照抄起步）**：

```pion
pub fn build_page(root : view::View, field : ui::Field, on_send : () -> Unit) -> Unit {
  <lg::PageShell
    in={root}
    title="Messages"
    trailing={fn(tr : view::View) -> Unit {
      <lg::BarPillGroup in={tr} label="Actions">
        <lg::Button flat ghost label="Search" on_press=>{ () }>
          <lg::Icon kind={.Search} size={15.0} />
        </lg::Button>
        <lg::Button flat ghost label="Info" on_press=>{ () }>
          <lg::Icon kind={.Info} size={15.0} />
        </lg::Button>
      </lg::BarPillGroup>
    }}
    bottom={fn(bot : view::View) -> Unit {
      <lg::ComposerBar in={bot} field={field} on_send={on_send} placeholder="Message" />
    }}
  >
    <ui::Col pad={16.0} gap={12.0}>
      <lg::SurfaceCard pad={16.0} gap={8.0}>
        <ui::Text text="Clean solid Apple Content Layer — glides under floating glass chrome." size={14.0} wrap />
      </lg::SurfaceCard>
    </ui::Col>
  </lg::PageShell>
}
```


### 00b. `lg::split_shell_node` / `<lg::SplitShell>`
- **适用场景**：响应式双栏 `NavigationSplitView`（`breakpoint=760.0`、`sidebar_width=264.0`）：宽屏默认渲染固定宽实色 `surface().sidebar` + `0.5pt` `surface().separator` 竖细线 + `.fill()` 详情区；传 `floating_sidebar=true`（`sidebar_inset=10.0`、`sidebar_radius=r_card`、`sidebar_pad=0.0`）在宽屏渲染 macOS Tahoe 浮动圆角液态玻璃侧栏岛（连续 `grouped_bg` 底面、零竖分割线、岛与详情之间留出 `1pt`（`floating_island_rim_w`，玻璃描边外伸量，详情从 `sidebar_inset + sidebar_width + 1` 起，任何详情内容都盖不到描边）、复用单层 `liquid_drawer_glass` 与落在 `detail` 之上的外阴影投射、自动借出 `SurfaceContext::Content` 杜绝玻璃嵌套；传 `sidebar_pad > 0` 时同步设置侧栏内边距与 `lend_enclosed` 同心缩进；详情槽内的 `<lg::PageShell>` 省略 `grouped` 时自动默认 `grouped=true` 保持无缝连续底色）；窄屏按 `show_detail()` 自动全屏切换侧栏或详情，绝不挤压截断。

### 00c. `lg::composer_bar_node` / `<lg::ComposerBar>`
- **适用场景**：苹果 Messages 级极简悬浮单层自适应液态玻璃输入胶囊（`min_height=44, r=22`，左侧扁平无框圆形 `+`/`Paperclip` 图标钮、中间透明无框 `ui::field`、右侧 `34pt` 正圆 `ArrowUp` 发送钮 + `36pt` 热区），零框套框、零矩形 `"Send"` 文字按钮。

### 00d. `lg::icon_node` / `<lg::Icon>`, `lg::liquid_back_button_node` / `<lg::BackButton>` & `packages/ui_svg` (`<ui_svg::SvgIcon>`)
- **适用场景**：内置 32 个 100% `paint::shape_of` 几何矢量图标（`ChevronLeft`、`Search`、`Plus`、`Paperclip`、`ArrowUp`、`Pin`、`Users`、`Info`、`Settings`、`Sparkles`、`Refresh`、`Minus` 等，1.6–1.8pt 线宽，零 emoji/字体依赖），以及单层悬浮自适应液态玻璃返回岛 `<lg::BackButton>`（`36×36` 正圆 `<` 岛或 `< Label` 胶囊岛，36pt 热区）。
- **自定义 SVG 图标 / 多色 SVG**：需要直接渲染原始 SVG 字符串（如产品自定义 24×24 图标、带 `stroke-linecap="square"`/`currentColor` 或多色矢量插画）时，引入独立包 `packages/ui_svg` 使用 `<ui_svg::SvgIcon in={p} xml={svg_xml} size={24.0} color={ink} />` 或 `<ui_svg::Svg ... />`（精确物理像素光栅化 + 4 端 GPU 模板染色、换主题 0 重光栅化；不影响不用 SVG 的 Wasm32 包体积）。

---

## Content Surfaces (Non-Glass — Use for Page Content)

所有页面正文、卡片、分组设置、代码块与背景底面均从这里选用（自动跟随所在子树 `<lg::Theme>` / `lg::provide_dark` 或全局 `lg::is_dark()` 切换浅/深苹果色板，**零 `Glass::liquid`**）：

### 0a. `lg::surface_in(v)` / `lg::surface()` & `lg::SurfacePalette` & 圆角语法
- **适用场景**：页面底色与内容层语义配色唯一权威来源（`canvas` / `grouped_bg` / `sidebar` / `card` / `card_secondary` / `well_bg` / `card_muted` / `ink` / `ink_secondary` / `ink_tertiary` / `separator` / `separator_strong` / `row_hover` / `row_selected` / `accent` / `accent_tint` / `positive` / `warning` / `danger` / `code_bg` / `code_header`）。
- **子树主题优先**：自定义业务节点优先调用 `lg::surface_in(v)` / `lg::colors_in(v)` / `lg::is_dark_in(v)`，使节点自动跟随最近的 `<lg::Theme>` / `provide_dark(_by)`（且跨 `View::show_scoped` Portal 继承）；仅在无 `View` 上下文时使用全局 `lg::surface()` / `lg::colors()` / `lg::is_dark()` 或显式 `lg::surface_for(dark)` / `lg::colors_for(dark)`。
- **圆角与分割线常量**（R1–R5，见 DESIGN.md Law 3）：容器三档 `r_overlay = 28.0`（浮层：外边距固定 12 保四角 32pt 控件同心，`28 - 12 = 16`；仅裸文字/标题块再内缩 `lg::overlay_text_inset = 8.0`，距外边 20，绝不靠撑大外边距牺牲同心）、`r_card = 20.0`（卡片）、`r_block = 12.0`（内容块）；标准控件统一 32pt 高（胶囊 `r = 16`），行高亮一律胶囊（`row_radius = 20.0`）；嵌套块 `max(R − pad, 12)`；`hairline_w = 0.5`、`lg::concentric(outer, inset)`；`r_sheet` / `r_panel` / `r_row` / `r_chip` 为兼容别名（28 / 28 / 20 / 16，deprecated）。
```pion
root.ground(fn() { lg::surface_in(root).canvas }) // 闭包经 `into` 成为响应式 Live，换主题自动重取
let inner_r = lg::concentric(lg::r_card, 8.0) // 12.0
```

### 0b. `lg::surface_card_node` / `<lg::SurfaceCard>`、`lg::card_row_node` / `<lg::CardRow>` & `lg::card_controls_node` / `<lg::CardControls>`
- **适用场景**：干净实色苹果内容卡片（`surface().card` 或 `secondary=true` 时 `surface().card_secondary` + `0.5pt` `surface().separator` 细边，零玻璃、零厚重外阴影）。**固定 `28pt` 同心圆角 + 双轨左右边距**：卡片外圆角按固定 `32pt` 控件圆角（`16pt`）+ 固定控件轨道边距（`12pt`）定死为 **`28pt`**（`r_overlay`，不随 `pad=` 动态变形）；裸内容距左右边 **`20pt`**（`12 + 8`）；`32pt` 控件维持 **`12pt`** 控件轨道（`12 + 16 == 28pt`）；`28pt` `Toggle` 在顶栏 / `<lg::CardRow>` 控件轨道内自动补 `2pt` 到 **`14pt`**（`14 + 14 == 28pt`）；卡片首/末直接子节点为 `<lg::CardRow>` / `<lg::CardControls>` / 无框 `<lg::List>` 时自动收敛顶/底边距至严格同心位（`List` 胶囊行 `r=20` 落 `8pt`、`8+20==28pt`，行内左右 `12pt`、`8+12==20pt` 与标题齐平），**无需手写任何 `radius=` / `pad=` / `padding(2)`**（注意 `List` / `CardRow` / `CardControls` 须作为卡片直接子节点，否则不会误借负边距）。
- **签名**：`surface_card_node(parent, body, radius?, pad?, pad_y?, content_inset?, gap~=0.0, secondary~=false, elevated~=false, well~=false, muted~=false, fill_by?, border_by?, border_width~=hairline_w, label~, title?, header?, trailing?, footer?, loc~)`；`card_row_node(parent, leading, trailing?, gap~=12.0, align~=Middle, loc~)`；`card_controls_node(parent, body, row~=false, gap~=8.0, align~=Middle, loc~)`。`elevated=true` 挂克制拟合微影（`well` / `muted` 不挂外影）；`well=true` 切凹槽井底色 `well_bg` 且默认 `r_block`（`12pt`）；`muted=true` 切降权卡底色 `card_muted`；`fill_by` / `border_by` / `border_width` 支持语义着色同时保留 `SurfaceContext::Content` 与同心圆角借用。
```pion
<lg::SurfaceCard title="Live Traffic" trailing={fn(tr) { <lg::Segmented in={tr} ... /> }} gap={12.0}>
  <ui::Text size={20.0} weight={700} color_by=>{lg::surface().ink} text="410 KB/s" />
  <lg::CardRow label="Auto Sync">
    <lg::Toggle label="Auto Sync" on_by=>{ sync.get() } on_change={fn(v) { sync.set(v) }} />
  </lg::CardRow>
  <lg::CardControls row gap={8.0}>
    <lg::Button label="Export" on_press=>{ () } />
    <lg::Button label="Inspect" prominent on_press=>{ () } />
  </lg::CardControls>
</lg::SurfaceCard>
```

### 0c. `lg::surface_section_node` / `<lg::SurfaceSection>`
- **适用场景**：iOS 分组内容区块（可选顶部小标题 + 默认双轨实色卡片 + 可选底部脚注，外部标题/脚注水平对齐卡片内容轨道 `20pt`；贴边自定义行可显式传 `pad=0.0`）。
- **签名**：`pub fn surface_section_node(parent : view::View, body : (view::View) -> Unit, header~ : () -> String = fn() { "" }, footer~ : () -> String = fn() { "" }, radius? : Double, pad? : Double, pad_y? : Double, content_inset? : Double, gap~ : Double = 0.0, loc~ : String = "") -> view::View`
```pion
<lg::SurfaceSection header="PREFERENCES" footer="Changes apply immediately." gap={14.0}>
  <lg::CardRow label="Automatic Updates">
    <lg::Toggle label="Automatic Updates" on_by=>{ on.get() } on_change={fn(v) { on.set(v) }} />
  </lg::CardRow>
</lg::SurfaceSection>
```

### 0d. `lg::surface_code_block_node` / `<lg::CodeBlock>`
- **适用场景**：自带标题条（语言标签 + 扁平 Copy 按钮，36pt 热区）与 `ui::scroll_row` 横向滚区的实色代码块，宽屏与 320pt 窄屏均绝不右侧截断。默认仅在视觉层裁掉至多一个尾部换行（`trim_trailing_newline=true`）并按列展开 `\t`（`tab_size=4`，传 `0` 关闭），`code()` 与 `on_copy` 原文不变。
- **签名**：`pub fn surface_code_block_node(parent : view::View, code : () -> String, lang~ : () -> String = fn() { "" }, runs? : () -> Array[text::Run], on_copy? : () -> Unit, max_height? : Double, radius~ : Double = r_row, trim_trailing_newline~ : Bool = true, tab_size~ : Int = 4, loc~ : String = "") -> view::View`
```pion
<lg::CodeBlock lang="pion" code="lg::assert_apple_ui(t, label=\"screen\")" max_height={180.0} />
```

---

## 常见需求 → 对应 `lg::*` 组件（严禁手搓）

| 常见业务需求 | 必须使用的 `lg::*` 组件 | 禁止手搓的做法 |
|---|---|---|
| 页面底色 / 卡片 / 分组区块 / 代码块 | `lg::surface()` / `lg::SurfaceCard` / `lg::SurfaceSection` / `lg::CodeBlock` | 严禁给页面内容套 `Glass::liquid` 或硬编码杂色 |
| 分组列表 / 折叠面板（默认实色卡片） | `lg::liquid_list_node`（默认 `glass=false`）/ `lg::liquid_disclosure_node`（默认 `glass=false`） | 严禁内容列表默认挂玻璃或手拼非同心圆角 |
| 内容面板 / 悬浮检查器 / 卡片 / 控制中心磁贴 | `lg::liquid_panel_node` / `lg::liquid_card_node`（默认实色；悬浮检查器/磁贴显式 `floating=true`）/ `lg::liquid_control_tile_node` | 严禁直接套 `Glass::liquid` 面板 |
| 浮动主按钮 / 次按钮 / 玻璃容器与内容层按钮 | `lg::liquid_button_node`（内容层与玻璃浮层内自动切苹果实色，无需手写 `flat=true`；顶栏悬浮槽自动保持液态玻璃；可显式传 `flat=true/false` 覆写，主按钮 `prominent=true`） | 严禁 `v.glass(Glass::liquid(...))` 拼按钮 |
| 图标按钮（圆/胶囊） | `lg::liquid_icon_button_node` | 严禁手动圆框 + `Glass::liquid` |
| 多图标合并胶囊操作组 | `lg::liquid_button_group_node` + `lg::LiquidGroupAction` | 严禁横排多个玻璃图标按钮硬贴 |
| 浮动工具栏 + 分割线 | `lg::liquid_toolbar_node` + `lg::liquid_toolbar_divider` + `flat=true, ghost=true` 按钮 | 严禁在工具栏内再放 `flat=false` 玻璃按钮 |
| 顶栏悬浮药丸操作组 | `lg::liquid_bar_pill_group_node`（紧凑 `lg_bar_pill_shadow`，内置 `flat=true, ghost=true` 按钮） | 严禁手写顶栏胶囊或套用大阴影弹层 |
| 顶部导航栏 | `lg::liquid_nav_bar_node`（默认 `glass=false`，左右槽放浮动玻璃岛） | 严禁玻璃栏里再嵌玻璃按钮 |
| 底部 Tab 栏 / iOS 26 折叠 Tab 栏 | `lg::liquid_bottom_tabs_node` / `lg::liquid_collapsible_tabs_node` | 严禁手写底栏放大镜 |
| 搜索栏 / 球形展开搜索框 | `lg::liquid_search_bar_node` / `lg::liquid_search_morph_node` | 严禁手写搜索变形动效 |
| 触发式下拉菜单 / 图标菜单按钮 / 独立命令面板 | `lg::liquid_menu_node` / `lg::liquid_menu_button_node` / `lg::liquid_menu_panel_node` | 严禁手写浮层菜单与键盘导航 |
| 下拉选择器（Select） | `lg::liquid_select_node` + `lg::LiquidSelectOption` | 严禁手写按钮 + 弹出列表 |
| 气泡弹层 / 悬浮提示 | `lg::liquid_popover_node` / `lg::liquid_popover_anchor_node` / `lg::liquid_tooltip_node` | 严禁绝对定位手绘气泡 |
| 弹窗 / 底部 Sheet / 操作表 / 侧边浮岛抽屉 | `lg::liquid_dialog_node` / `lg::liquid_sheet_node` / `lg::liquid_action_sheet_node` / `lg::liquid_drawer_node` + `lg::DrawerSide` | 严禁手写模态遮罩、拖拽关闭与 Escape 关闭 |
| 开关 / 滑块 / 分段控制 / 步进器 / 标签 | `lg::liquid_toggle_node` / `lg::liquid_slider_node` / `lg::liquid_segmented_node` / `lg::liquid_stepper_node` / `lg::liquid_chip_node`（放在内容层容器 `SurfaceCard`/`PageShell` body/`List` 或玻璃浮层 `Sheet`/`Drawer`/`Dialog`/`Popover` 内时，通过 `SurfaceContext::Content` 自动切统一苹果实色控件体系，零玻璃叠玻璃，无需到处手写 `flat=true`；浮在画布/顶底栏上的自动保持液态玻璃，也可显式传 `flat=false/true` 覆写） | 严禁手写按压折射透镜；严禁内容层里的控件用玻璃 |
| 文本输入 / 选择器 / 复选框 / 单选组 | `lg::liquid_text_field_node` / `lg::liquid_select_node` / `lg::liquid_checkbox_node` / `lg::liquid_radio_group_node`（内容层与浮层内自动切统一凹槽/实色底，零玻璃叠玻璃） | 严禁在玻璃内再嵌玻璃输入项 |
| 轻提示 / 徽标 / 进度条 / 进度环 | `lg::liquid_toast_node` / `lg::liquid_badge_node` / `lg::liquid_count_badge_node` / `lg::liquid_progress_bar_node` / `lg::liquid_progress_ring_node` | 严禁手写状态色与进度动画 |
| 局部浅/深色子树（同窗并排深浅色 + Portal 自动继承） | `lg::theme_node` / `<lg::Theme dark={...}>` + `lg::provide_dark` / `lg::provide_dark_by` / `lg::is_dark_in(v)` / `lg::colors_in(v)` / `lg::surface_in(v)` | 严禁在多主题子树里硬读全局 `lg::is_dark()` / `lg::colors()` / `lg::surface()` |
| 连续平面→玻璃浮升容器 | `lg::lg_glass_lift_surface`（静止 `strength <= 0.001` 零玻璃，浮起渐现） | 严禁手动插值 `Glass::liquid` 或静止留 `alpha=0` 玻璃 |
| 毛细融合 / 放大镜 / 自适应亮度 / 渐进模糊 | `lg::liquid_merge_node` / `lg::liquid_magnifier_node` / `lg::liquid_adaptive_surface_node` / `lg::liquid_progressive_blur_node` | 严禁手调 shader 参数 |
| 自定义 SVG 字符串图标 / 多色 SVG | `packages/ui_svg`：`<ui_svg::SvgIcon>` / `<ui_svg::Svg>` / `ui_svg::register` | 严禁把原始 `<svg>` 手工改写成近似几何多边形或拼接 `View::shapes` |
| 单测苹果双层 UI 门禁 | `lg::assert_apple_ui` / `lg::apple_audit_policy` / `lg::audit_glass` / `lg::assert_no_nested_glass` / `lg::count_liquid_glass` | 严禁肉眼检查代替自动门禁 |
| 纵向/横向可滚动区域 | `ui::scroll_box` / `ui::scroll_row` / `kit::scroll_area` | 严禁在已有兄弟节点的容器上直接 `.scrolls(...)` 或遗漏 Flex 祖先 `.fill()` / `min_height(0)` |

---

## 一、按钮与操作（Buttons & Actions）

### 1. `lg::liquid_button_node` / `<lg::Button>`
- **适用场景**：独立液态玻璃胶囊按钮（默认 `height=32.0`（胶囊 `r=16`）、`pad_x=12.0`，自动扩展 `36pt` 热区），主操作传 `prominent=true`，玻璃容器内部传 `flat=true`、`ghost=true`。多激活工具栏按钮传 `neutral_active=true` 可使用中性半透明选中底，避免同时泛蓝。实色按钮（`flat=true`）另有：`secondary=true` 次级按钮（主按钮旁的取消/次要操作：不透明抬升纸面底，浅色 `card` 铺满整个 frame、无内描边，靠框外 `(1.0, 0.5, 0x00000033)` 接触阴影分界（外轮廓与 `prominent` 一致）；深色 `card_secondary` + `0.5pt` `separator_strong` 细描边，hover/press 叠在其上；与 `prominent`/`ghost`/`tint` 同传时不生效）；`radius=7.0` 等改为该半径的圆角矩形（上限 `height / 2`，玻璃按钮忽略），桌面紧凑按钮用。
- **签名**：`pub fn liquid_button_node(parent : view::View, label : () -> String, press : () -> Unit, content? : (view::View) -> Unit, tint~ : Int64 = clear, surface~ : Int64 = clear, flat~ : Bool = false, prominent~ : Bool = false, interactive~ : Bool = true, disabled~ : () -> Bool = fn() { false }, ghost~ : Bool = false, height~ : Double = button_h, pad_x~ : Double = button_px, active~ : () -> Bool = fn() { false }, neutral_active~ : Bool = false, secondary~ : Bool = false, radius? : Double, loc~ : String = "") -> view::View`

### 2. `lg::liquid_icon_button_node` / `<lg::IconButton>` & `lg::LiquidButtonSize`
- **适用场景**：浮动单层玻璃圆形图标按钮（`Small=28pt` / `Regular=32pt` / `Large=40pt`）。

### 3. `lg::liquid_button_group_node` & `lg::LiquidGroupAction`
- **适用场景**：多个相关图标操作共用同一片单层液态玻璃胶囊。

### 4. `lg::liquid_control_tile_node` & `lg::liquid_control_item_node` & `lg::flight_icon`
- **适用场景**：控制中心风格悬浮液态玻璃磁贴（单层玻璃，内部 `floating=true`）以及卡片内扁平切换项（零玻璃）。

---

## 二、工具栏与导航（Toolbars & Navigation）

### 5. `lg::liquid_toolbar_node` / `<lg::Toolbar>` & `lg::liquid_toolbar_divider` / `<lg::ToolbarDivider>`
- **适用场景**：单层液态玻璃浮动工具栏容器（`height=38.0, r=19.0, pad=3`，内放 32pt `flat=true, ghost=true` 按钮与分割线）。

### 5b. `lg::liquid_bar_pill_group_node` / `<lg::BarPillGroup>`
- **适用场景**：顶栏悬浮液态玻璃药丸操作组（紧凑外阴影 `lg_bar_pill_shadow()`，防止相邻 6pt 间距药丸互相渗出光晕；内部按钮一律 `flat=true, ghost=true`）。

### 6. `lg::liquid_nav_bar_node` / `<lg::NavBar>`
- **适用场景**：页面顶部导航栏（默认 `height=46.0`、透明布局层 `glass=false`，左右槽托管独立单层玻璃岛）。

### 7. `lg::liquid_bottom_tabs_node`、`lg::liquid_collapsible_tabs_node` & `lg::liquid_search_morph_node`
- **适用场景**：iOS 26/27 浮动液态玻璃底部 Tab 栏（默认 `tabs_h = 60.0pt`，按压拖拽触发折射放大镜）、滚动自动折叠 Tab 栏与双岛变形搜索框。
- **紧凑高度（`height < 56.0`，图标+标签下限 `36.0pt`）**：默认 `tab_face` 自动按 `tab_icon_size(height)` 缩放；显式自定义本地化标签传 `faces=[icon_tab_face(kind, label, icon_size=tab_icon_size(height)), ...]`，确保图标与文字留在选中/焦点胶囊内。

---

## 三、面板、列表与浮层（Panels, Lists & Overlays）

### 10. `lg::liquid_panel_node` / `<lg::Panel>`
- **适用场景**：默认渲染干净实色苹果内容卡片（`floating=false`）；显式传 `floating=true` 时挂载 75% 对称高密度单层液态玻璃（悬浮检查器如 `OPTICAL PARAMETERS`）。
- **签名**：`pub fn liquid_panel_node(parent : view::View, body : (view::View) -> Unit, radius~ : Double = ovl_panel_radius, pad~ : Double = ovl_panel_pad, gap~ : Double = 0.0, floating~ : Bool = false, label~ : () -> String = fn() { "Panel" }, loc~ : String = "") -> view::View`

### 11. `lg::liquid_card_node` / `<lg::Card>`
- **适用场景**：固定宽高（`w × h`）卡片容器，默认实色苹果卡片（`floating=false`）；控制中心悬浮磁贴显式传 `floating=true` 启用液态玻璃折射。
- **签名**：`pub fn liquid_card_node(parent : view::View, w : Double, h : Double, label : () -> String, content~ : (view::View) -> Unit = fn(_v) { () }, radius~ : Double = tile_size / 2.0, angle~ : Double = 45.0, floating~ : Bool = false, press? : () -> Unit, light? : InteractiveHighlight, loc~ : String = "") -> view::View`

### 12. `lg::liquid_list_node` & `lg::LiquidListRow`
- **适用场景**：设置页与分组列表容器。页面画布上多行分组列表与 `SurfaceCard` / `SurfaceSection` / `Panel` 统一为固定 **`28pt`** 圆角卡片（`pad = 8`，40pt 行为 **`20pt` 胶囊**，`8 + 20 == 28pt` 四角严格同心，含首末行 hover/active 高亮；行内左右 `12pt`，文字齐平 **`20pt`** 且顶底距 **`18.2pt`** 与 `SurfaceSection` 一致；分隔线从文字起点缩进至行尾 `20pt` 齐平）；单行分组（如 Sign Out）保持 40pt / `20pt` 胶囊（`pad = 0`、左右 `20pt`）。在 Drawer / Sheet / Dialog / Popover / Panel / SurfaceCard / Disclosure 内省略 `flat` 即无外框（杜绝卡片套卡片），行高亮一律胶囊 `row_radius = 20`（在 `pad=0` 的 `28pt` 卡片内自动补 `8pt` 同心内距，`8 + 20 == 28`），默认无分割线、行距 2pt；显式 `flat=false` 时卡片取 `max(R − pad, 12)` 同心块。仅悬浮弹层独立列表显式传 `glass=true`。
- **行对齐**：行最小高 40pt，`py = (40 - 19.6) / 2 = 10.2`，单行严格上下居中；`Along::Start` 让折行标题与 `subtitle` 多行行的 icon / value / chevron 对齐首行（icon `0.8`、chevron `2.8`、value 按 `ui::line_baseline` 落在标题基线上）。
- **签名**：`pub fn liquid_list_node(parent : view::View, rows : () -> Array[LiquidListRow], header~ : () -> String = fn() { "" }, footer~ : () -> String = fn() { "" }, dividers? : Bool, flat? : Bool, glass~ : Bool = false, radius? : Double, loc~ : String = "") -> view::View`；JSX：`<lg::List rows={...} header="..." flat? dividers? radius? />`

### 13. `lg::liquid_disclosure_node` / `<lg::Disclosure>`
- **适用场景**：可展开/收起折叠面板（默认 `glass=false` 为干净实色苹果卡片，`r=20, pad=4`，header 为胶囊 `h / 2`；悬浮弹层内显式传 `glass=true`）。
- **签名**：`pub fn liquid_disclosure_node(parent : view::View, title : () -> String, open : () -> Bool, on_toggle : (Bool) -> Unit, content : (view::View) -> Unit, subtitle~ : () -> String = fn() { "" }, disabled~ : () -> Bool = fn() { false }, glass~ : Bool = false, loc~ : String = "") -> view::View`

### 14–16. 悬浮弹层与模态容器（单层液态玻璃）
- `lg::liquid_popover_node` 自带触发按钮，`disabled=fn() { ... }` 只禁用按钮，弹层仍由 `open` 控制。标准按钮用 `lg::liquid_popover_button_node`。
- 按钮和弹层锚点分开时，用 `lg::liquid_popover_anchor_node`。用 `anchor_look` 摆放定位盒，在按钮里更新 `open`，通过 `set_open` 接收关闭请求。定位盒不会响应点击、进入 Tab 顺序或被读成按钮。
- 点弹层外面默认会收起弹层，也会点到下面的控件。只想收起时传 `modal=true`（`liquid_popover_node`、`liquid_popover_anchor_node`、`liquid_popover_button_node`、`liquid_menu_node`、`liquid_menu_button_node`、`liquid_select_node`）：弹层打开时外面收不到点击、拖动、滚轮和 Tab，开始收起就恢复。弹层里再打开菜单或弹层时，`host` 传弹层的内容节点；传页面根节点时里层也要 `modal=true`，否则收不到输入。严禁再铺一层全屏透明节点拦截点击。
- `lg::liquid_tooltip_node`
- `lg::liquid_dialog_node` / `<lg::Dialog>`（70% 对称密度，`r=28, inset=12`，胶囊按钮默认高 32pt，字号放大时按需增高，圆角半径始终为按钮高度的一半；`destructive=true` 将确认动作按钮设为高对比度红色，浅/深色在静止、悬停与按下叠层下均 ≥ 4.5:1）
- `lg::liquid_sheet_node` / `<lg::Sheet>`（80%→86% 双档 detent 响应）与 `lg::liquid_action_sheet_node`
- `lg::liquid_nav_push_node` / `<lg::NavPush>`（iOS 导航推入/弹出栈：按容器自身宽度滑入与 `-28%` 底页视差、渐暗遮罩及可选左侧边缘右滑返回）
- `lg::liquid_tab_search_dock_node` / `<lg::TabSearchDock>`（iOS 26/27 底部标签栏与搜索球连续液态玻璃形变：单颗左侧玻璃胶囊收拢为返回球 + 搜索胶囊 + 取消球，零交叉淡化）
- `lg::liquid_drawer_node` / `<lg::Drawer>`（80% 浮岛侧栏抽屉，`DrawerSide::Leading | Trailing`）

---

## 四、菜单、选择、表单与反馈（Menus, Controls, Inputs & Feedback）

- **菜单与选择**：`liquid_menu_node`、`liquid_menu_button_node`（`chevron=true` 在文字后加选择器的下拉箭头；`disabled=` 与 `liquid_select_node` 同口径：变暗、不取按压与焦点，打开中切为禁用即收起）、`liquid_menu_panel_node`、`liquid_select_node`、`liquid_segmented_node` / `<lg::Segmented>`、`liquid_swatch_grid_node`、`liquid_color_picker_node`
- **表单与控件**：`liquid_text_field_node` / `<lg::TextField>`（`flat=true` 与悬浮玻璃态一律 `16pt` 全胶囊（R1），与 Button / SearchBar / Segmented 一致；`radius?` 可覆盖；行盒固定 `13.5 × 1.4`，各宿主一致垂直居中）、`liquid_search_bar_node` / `<lg::SearchBar>`、`liquid_toggle_node` / `<lg::Toggle>`、`liquid_slider_node` / `<lg::Slider>`、`liquid_checkbox_node` / `<lg::Checkbox>`、`liquid_radio_group_node`、`liquid_stepper_node` / `<lg::Stepper>`、`liquid_chip_node` / `<lg::Chip>`
- **反馈**：`liquid_toast_node` / `<lg::Toast>`、`liquid_badge_node` / `<lg::Badge>`、`liquid_count_badge_node` / `<lg::CountBadge>`、`liquid_progress_bar_node` / `<lg::ProgressBar>`、`liquid_progress_ring_node` / `<lg::ProgressRing>`
- **动态字号分级与大字预览（Dynamic Type & Large Content Viewer）**：`DynamicTypeRole`（`Chrome <= 1.25x`、`Overlay <= 1.6x`、`Content` 无上限）、`provide_dynamic_type_role` / `provide_dynamic_type_tighten` / `<lg::DynamicTypeScope>`；内置于 `BackButton`、`Button`、`IconButton`、`BottomTabs`（无 `on_menu` 时），其他自定义限幅控件通过 `attach_large_content_viewer` 接入（`ui::font_scale() >= 1.6` 触控长按弹出居中液态玻璃大字 HUD，松手触发/滑出取消）。

---

## 五、光学物理原语与动效控制器（Optical Physics & Motion）

- `liquid_drop_node` / `liquid_drop_glass`：独立透明玻璃块（官网首屏的玻璃砖）：`side()` / `radius()` 随信号变化，圆形透镜到圆角方块连续过渡；画在它之前的内容（如 logo）从平面原样透出，只有厚边折射与色散；参数 `rim_light`（顶边高光）、`lip`（内沿唇边）、`shadow`（砖下淡投影）、`veil`、`refraction`。默认值避开渲染器两个行为：clear 玻璃的折射随 tint alpha 增大，为 0 时完全不折射、低于约 0.06 时只在最边缘弯几个点（`veil` 默认 0.07，最小 0.02）；blur 小于 0.1 时宿主强制 1.2pt 模糊（固定 0.1）。
- `liquid_merge_node` / `LiquidMerge`、`liquid_adaptive_surface_node` / `adaptive_glass`、`liquid_magnifier_node`、`liquid_progressive_blur_node`、`lg_glass_lift_surface`（静止 `strength <= 0.001` 零玻璃，浮升渐现单层玻璃）、`DampedDrag`、`InteractiveHighlight`、`dark_ctx` / `provide_dark` / `provide_dark_by` / `theme_node` / `<lg::Theme>`（同时传 `dark` 与 `dark_by` 时 `dark_by` 优先；都省略则重置回全局 `set_dark`）/ `is_dark_in` / `colors_in` / `colors_for` / `surface_in` / `surface_for` / `set_dark` / `is_dark` / `set_accent` / `accent_override_now` / `colors()` / `ui_theme()` / `words_at()` / `alpha()` / `over()`。

---

## 六、审计门禁（Audit Gates）

### `lg::assert_apple_ui`、`lg::apple_audit_policy`、`lg::audit_glass`、`lg::assert_no_nested_glass` & `lg::count_liquid_glass`
- **`lg::audit_glass(t, label~="scene", max_glass_coverage~=0.45, allow_large_overlay~=false)`**：同时检测 Law 2 静态玻璃之间或瞬态液滴之间的重叠/嵌套、Law 1 内容层滥用静态液态玻璃（总面积 > 45% 或单块 > 65%w × 55%h）与 `t.unasked_faults()`。按压或拖拽时，液滴可与静态玻璃重叠，仍计入 `count_liquid_glass`。
- **`lg::assert_apple_ui(t, label~="scene", max_glass_coverage~=0.45, allow_large_overlay~=false)`**：一站式校验 `assert_no_nested_glass` + `t.assert_scrollable()` + `t.assert_audit_with(lg::apple_audit_policy())`。`lg::apple_audit_policy()` = 风格无关的 `ui::AuditPolicy::default()`（即 `t.assert_ui_craft()`）+ 同心圆角（`with_concentric_corners()`，`t.corner_faults()`）：同心圆角是苹果风格的设计语言规则，只由 `lg` 门禁打开，其它风格库跑 `t.assert_ui_craft()` 或自己的 `ui::AuditPolicy`。`t.assert_ui_craft()` 含圆角径向净空门禁 `t.corner_clearance_faults()`：容器 `radius >= 14pt` 时，文字与内嵌直角子盒距圆角弧须保留 `>= 4pt` 净空；对自带 `padding` 的插槽如 `liquid_sheet_node`/`liquid_drawer_node` 的 `body(b)`，文字应放进子盒 `b.box(fn(t) { t.words(...) })`，因 `View::words` 直接挂在容器节点自身时不计入该节点自身 `padding`。
```pion
lg::assert_apple_ui(t, label="main_screen")
```
