# Invar

Invar 是一个纯 Pion 编写的「细粒度 Signals + 保留模式纯节点树」跨端 GPU UI 框架：**纯 Pion 原生运行时、零 DOM 控件**，直接驱动七端原生/Web GPU 宿主渲染与排版。

Invar is a pure-Pion, fine-grained-Signals + retained-mode pure-node-tree cross-platform GPU UI framework (**native Pion runtime, zero DOM widgets**), targeting seven native and web GPU hosts.

## For AI Agents

If you are an AI coding agent (Claude Code, Codex, Cursor, etc.) working with Invar:

1. **Read [`AGENTS.md`](AGENTS.md) first** before writing or modifying any code.
2. **Never run blocking IO on the render thread**: isolate all network, filesystem, process, and heavy compute work on a background thread using `ui::Worker::pair()` + `ui::WorkerCtx::run_loop()` + `worker.bind()` + `ui::wake_now()` + `#render_thread` (use `ui::Worker::inline()` for `wasm32` and `ui::Tester` tests; see [`examples/worker_app/`](examples/worker_app/)).
3. **Build all Liquid Glass UI with `packages/lg` (never hand-roll `paint::Glass::liquid`)**: pick components from [`packages/lg/CATALOG.md`](packages/lg/CATALOG.md), follow [`packages/lg/DESIGN.md`](packages/lg/DESIGN.md), and verify with `lg::assert_no_nested_glass` and native offscreen rendering (`film::picture` / `film::film`).
4. **Scrolling & Flex Layout**: default to `ui::scroll_box(parent, fn(body) { ... })` / `ui::scroll_row(...)` (or `kit::scroll_area`) to create a dedicated scrollable child container with `.fill()`, scrollbar (`ui::tree_scroll_bar()`), and drag-claim takeover wired automatically. Every flex ancestor from `root` down to a scroller **must bound its height** (`.fill()`, `.grow(Is(1.0)).basis(Is(Some(0.0))).min_height(Is(Some(0.0)))`, or fixed `.height(Is(Some(h)))`); never call `.scrolls(...)` directly on a container that already has sibling children; always assert `t.scroll_faults().length() == 0` (or `t.assert_scrollable()`) in UI unit tests.

---

## 双线程渲染与 Worker 骨架 / Dual-Thread Worker Architecture

Invar 渲染线程专注于细粒度 `Signals`、纯节点树排版与 GPU 帧提交；所有阻塞 IO 与重计算通过 `ui::Worker::pair()` 放到独立 OS 线程，结果通过线程安全的 `ui::wake_now()` 唤醒主循环并在帧前（`ui::on_before_frame`）自动 drain 到 `Signals`。`wasm32` 与确定性 `ui::Tester` 单测可直接切换为 `ui::Worker::inline()`，100% 复用同一套视图与命令处理逻辑（完整范例见 [`examples/worker_app/`](examples/worker_app/)）：

```pion
let (worker, ctx) : (ui::Worker[Cmd, Ev], ui::WorkerCtx[Cmd, Ev]) = ui::Worker::pair()
scope(world, fn(s : Scope) -> Unit {
  spawn(s, fn() -> Unit {
    ctx.run_loop(fn(cmd, emit) { handle_cmd(world, cmd, emit) })
  })
  ui::run("Invar App", fn(root) { build_view(root, worker) })
  worker.close()
})
```

---

## 七端宿主现状 / 7-Platform Host Matrix

五端 GPU 渲染器（Metal / GLES3 / D3D11 / WebGPU / WebGL2 回退）保持完全同步，包含 15 点 2-trimmed mean 抗乒乓时域自适应液态玻璃与 9-tap 小 sigma 渐进模糊。桌面 Web 默认优先 WebGPU，移动端、Safari/WebKit（冷启管线拆分前）及无支持/故障环境自动无损回退 WebGL2（显式 `?INVAR_WEB_BACKEND=webgpu|webgl2` 覆盖；WebGPU 读回使用 `await H.renderPixelsAsync()`）。

| 平台 | 渲染后端 | 文本与系统集成 | 核心源码 | 验证门禁 |
|---|---|---|---|---|
| **macOS** | Apple Metal | CoreText / AppKit / AVFoundation | `packages/host/native/apple_*.m`, `mac_app.m` | `invar host-check` / `packages/lg_shots` |
| **iOS** | Apple Metal | CoreText / UIKit | `packages/host/native/apple_*.m`, `ios_app.m`, `ios_share.m` | `bash scripts/check-ios-host.sh` |
| **Android** | EGL / GLES3 | NDK / JNI / FramePacer / Android Text | `packages/host/native/gles_render.h`, `android_host.c`, `android/` | `bash scripts/check-android-host.sh` |
| **Linux** | EGL / GLES3 | GTK4 / Pango / Cairo (`libsoup-3.0` / WebKit via `dlopen`) | `packages/host/native/gles_render.h`, `linux_*.c` | `bash scripts/check-linux-host.sh` |
| **HarmonyOS**（API 18 起） | EGL / GLES3 | ArkTS 壳（`ohos/`）/ OH_Drawing 排版 / 系统输入法、剪贴板与文字菜单；已在 OpenHarmony 模拟器上跑通；网页、视频、通知未接 | `packages/host/native/gles_render.h`, `linux_render.c`, `ohos_*.c` | `OHOS_NDK_HOME=… bash scripts/check-ohos-host.sh` |
| **Windows** | Direct3D 11 | DirectWrite / Win32 | `packages/host/native/win_render.cpp`, `win_*.c*` | 五端着色器同步门禁 |
| **Web** | WebGPU（桌面默认主后端）/ WebGL2（移动端、Safari/WebKit 与异常回退；`?INVAR_WEB_BACKEND=webgpu\|webgl2`） | `wasm32` + JS Host Bridge（支持 `wasm-opt -Oz`、`H.renderPixelsAsync()`） | `packages/host_web`, `web/host_webgpu.js`, `web/host.js`, `web/pion_host_bridge.mjs` | `invar web build && invar web check` |

Web 发布时可用 `invar web build --no-auto-tools --precompress`，避免因机器上恰好安装了工具而改变产物。此时只生成 gzip 压缩副本，跳过 Brotli。需要优化时，把 `PION_WASM_OPT` 和 `INVAR_ESBUILD` 分别设为固定版本的可执行文件绝对路径。省略该选项时仍按原有规则自动探测工具。

**可选 PCM 输出**：先问 `hostapi::audio_out_supported()`，再用 `hostapi::AudioOut::open(48000, 2, 2048)` 请求 48 kHz、容量 2048 帧的交错立体声。旧桥与未安装输出钩子的原生宿主返回 `None`。Web 需要安全上下文、AudioWorklet 和允许加载 Blob 模块的 CSP；跨源隔离时使用共享环形缓冲，否则使用有界消息队列。`Initializing` 时写入返回 0，`Suspended` 时可在用户手势内调用 `resume()`。`write_floats` 的 `start` 和 `count` 按 Float 元素计，返回已接收的**帧数**，短写后按返回值的两倍推进偏移。`queued_frames()` 包含尚未确认消费的帧。用完或进入 `Failed` 后调用 `close()`。

Web 宿主停止或应用调用 `hostapi::exit` 时，已打开和正在初始化的输出都会关闭。此后 `audio_out_supported()` 返回 `false`，不能再打开输出。

iPad 指针输入遵循应用的 [`UIApplicationSupportsIndirectInputEvents`](https://developer.apple.com/documentation/bundleresources/information-property-list/uiapplicationsupportsindirectinputevents) 配置。设为 `YES` 时，UIKit 将鼠标或触控板的按键事件标为 `UITouchTypeIndirectPointer`，宿主按鼠标处理。设为 `NO` 时，UIKit 按直接触摸兼容派发，宿主无法据此区分指针和手指。应用未声明该键时，iOS 17 及以后默认开启，此前默认关闭。

---

## 56 个包架构总览 / 56-Package Layout

| 层级 | 包列表 | 数量 | 职责说明 |
|---|---|---:|---|
| **Layer 0（基础库）** | `collections`、`utf16`、`halt`、`redacted`、`causal`、`dmath`、`color`、`codec`、`signals`、`machine`、`headless_core`、`text`、`shader_source`、`layer0_check` | 14 | 零依赖集合与排序/迭代原语（`OrderedMap`/`OrderedSet`/`LruCache`/`Cell`）、UTF-16/UTF-8 文本索引、中止与跨端 IO、敏感信息脱敏、因果追踪、确定性数学（含 0-ULP IEEE-754 编解码）、颜色空间、二进制与 JSON 编解码、细粒度响应式 Signals、有限状态机、无视图纯交互状态机（`headless_core`）、Unicode（Bidi/断行/字素）、可移植 GLSL→MSL/HLSL 着色器词法校验与转译（`shader_source`）及联合检查 |
| **Layer 1A（布局与绘制基础）** | `flex`、`pixels`、`paint`、`damage`、`layer1a_check` | 5 | Flexbox 布局、图像解码（PNG/JPEG/WebP）、矢量/圆角/液态玻璃绘制指令、脏区与遮挡裁剪及联合检查 |
| **Layer 1B（图形与效果引擎）** | `shape`、`svg`、`ui_svg`、`font`、`skia`、`ui_effect`、`layer1b_check` | 7 | 文本塑形、SVG 解析与渲染、字体管理、2D 路径光栅化、后处理效果及联合检查 |
| **Layer 2（节点树、动效、导航与交互框架）** | `view`、`ui_context`、`headless`、`ui`、`motion`、`editor`、`nav` | 7 | 保留模式纯节点树与 `ViewBlock` 快路径（`view`）、跨 Portal 响应式树作用域上下文（`ui_context`）、无头交互与无障碍原语（`headless`）、主题/输入法/只读选区与超链接/`ui::Worker`/6 道自动 UI 门禁/`InputTape` 回放/桌面缩放拖拽文件手柄/离屏 `Tester`（`ui`）、闭式弹簧与液态物理动效（`motion`，依赖 `view`/`ui`）、多行编辑器与光学放大镜（`editor`）、原生栈与手势导航（`nav`） |
| **Layer 3（宿主桥接、出片与基础套件）** | `hostapi`、`host`、`host_web`、`film`、`kit`、`icons` | 6 | 统一宿主 ABI、七端原生宿主、Web 宿主、确定性离屏出图/录片引擎（`film`）、基础 UI 套件（`kit`）、纯矢量图标集（`icons`） |
| **领域组件与系统扩展** | `code_field`、`terminal`、`player`、`media`、`figure`、`webpage`、`updater`、`textdiff`、`runfs` | 9 | 语法高亮代码编辑器、VT100/ANSI 终端、媒体播放状态机、媒体容器与转码、图表/插图组件、网页容器与桥接、SHA-512 + Ed25519 自更新验签、Myers 文本差分、沙箱文件系统 |
| **Liquid Glass 组件与展台** | `glass`、`lg`、`lg_pages`、`lg_shots`、`lg_web` | 5 | Liquid Glass 原语层（`glass`）与高层 iOS 27 液态玻璃组件库（`lg`，含单层液态玻璃编辑条 `edit_bar` 与 `audit_glass` 门禁）构成两层架构，以及展厅页面、Metal 离屏出图器、WebAssembly 展台 |
| **站点与性能基准** | `site`、`bench`、`bench_gpu` | 3 | 官方展示站点、Layer-1 CPU 基准套件、Layer-2 同步 GPU 帧时基准套件 |
| **合计** | `packages/*` | **56** | 全量纯 Pion 原生构建 |

---

## 快检与统一 CLI / Quick Checks & `invar` CLI

推荐使用统一的 `invar` CLI（运行 `bash scripts/install.sh` 安装到 `PATH`，或直接调用 `python3 scripts/invar`），并配置 `PIONC=/path/to/pionc2`（同目录含 `qbe` 与 `libpionrt.a`）：

```sh
# 1. 环境体检、静态审计、格式/类型检查与全量单测（支持 --json）
invar doctor --json
invar audit --json
invar check --json
invar test --json
invar docs PageShell --json     # 查规则/设计/组件目录/CLI/包与 pub 符号（file:line + 签名 + 注释）

# 2. 新建 Pion-JSX 应用与 WebAssembly 验证
invar new my_app --template jsx-app
invar web check --json          # 编译 lg_web.wasm + node --check + 导入表校验
invar web dev                   # 启动本地 Web 预览

# 3. 离屏出图/像素对比（packages/film 支持 macOS Metal 与 Linux EGL/GLES3 llvmpipe）与原生宿主门禁
invar shot                      # --all：一次编译、逐 preset 出图到 <out>/<preset>/（默认 3x），逐项汇总
invar diff                      # 单图或目录批量离屏 PNG 像素差分（--ratio-threshold / --top / --fail-above / --sbs）
invar host-check
```

`invar audit <app_dir>` 还会检查应用打包配置中已于 2026-12-24 移除兜底读取的旧框架前缀键名，不扫描源码（`INVAR_E026_RETIRED_APP_KEY`：`*.plist` 顶层已知键改为 `Invar<Name>`，`*.rc` 资源名改为 `INVAR_ENV`，其引用的文本文件、内联块及 Android `AndroidManifest.xml` 中 `application` 直接子级 `dev.invar.env` 改为 `INVAR_<NAME>=`）。钉的 Invar 若早于 2026-12-16，它只认旧名，改名必须和升钉放在同一个 PR。

可选的原生像素对比核心可提前构建。 `invar diff` 会自动使用 `target/invar-pixel-compare`，也可用 `INVAR_PIXEL_COMPARE_BIN` 指定预编译文件。缺少可用预编译文件时，命令使用 Python 标准库路径。

```sh
pionc2 build --locked packages/pixel_compare -o target/invar-pixel-compare
```

单包开发快检也可以直接调用 `pionc2`：

```sh
pionc2 check examples/jsx_app
pionc2 test examples/jsx_app
pionc2 build --release --target wasm32 packages/lg_web
```

---

## Benchmark 用法 / Benchmarks

使用统一的 `scripts/bench.sh` 一键运行 Layer-1 CPU、Layer-2 GPU（Apple Metal / Linux GLES3）与 `lg_web.wasm` 体积基准，并支持 JSON 报告与 A/B 回归对比：

```sh
# 全量基准（CPU + GPU + wasm32）并导出基线 JSON
PIONC=/path/to/pionc2 bash scripts/bench.sh --out baseline.json

# 与基线做 A/B 回归对比（P50 变化超过 +10% 标为 REGRESSION）
PIONC=/path/to/pionc2 bash scripts/bench.sh --compare baseline.json

# 仅跑 CPU 基准或按名称过滤
PIONC=/path/to/pionc2 bash scripts/bench.sh --cpu-only --filter flex
```

---

## 文档导航 / Documentation

- [`AGENTS.md`](AGENTS.md) — 仓库架构红线、双线程 Worker 规范、统一 `invar` CLI 与快检命令
- [`packages/lg/DESIGN.md`](packages/lg/DESIGN.md) — Liquid Glass 五大光学与架构铁律
- [`packages/lg/CATALOG.md`](packages/lg/CATALOG.md) — `packages/lg` 一页纸组件速查目录与复制即用样例
- [`docs/upgrade/`](docs/upgrade/) — 升级 Invar 时应用要改的地方，附改前改后的代码
- [`examples/jsx_app/`](examples/jsx_app/) — 推荐标杆：纯 Pion-JSX + Leading-Dot `.Enum` + `ui::Worker` + `packages/lg` 应用
- [`examples/worker_app/`](examples/worker_app/) — 标准双线程 Builder API Invar App 完整范例

---

## License

Invar is licensed under the [MIT License](LICENSE).

Attribution notices for Apache-2.0 and other third-party components included or adapted in this repository are documented in [`NOTICE`](NOTICE), [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), and the [`LICENSES/`](LICENSES/) directory.
