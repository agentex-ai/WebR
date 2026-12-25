# RFC-0001：WebR 核心系统架构、内存模型、AIOS/Linux 隔离与体积预算

- **RFC 编号**：0001
- **标题**：Core Architecture, Memory Model, Tiered Scheduler, AIOS/Linux Isolation & Binary Size Budget
- **状态**：Frozen v1.0-rc1
- **关联文档**：[RFC-0002](./RFC-0002-dom-js-eventloop.md) · [RFC-0003](./RFC-0003-semantic-apir-action.md) · [RFC-0004](./RFC-0004-network-state-protocol.md) · [RFC-0005](./RFC-0005-verification-roadmap.md)

---

## 1. 背景与研发目标

传统浏览器（Chromium / Gecko / WebKit）的核心工程复杂度集中在视觉呈现管线（CSS Box Layout、排版引擎、字体 Shaping、2D/3D GPU 合成、媒体编解码、桌面 UI 与扩展生态），导致单实例体积达 150–400 MB、常驻内存数百 MB、冷启动秒级。

**WebR** 重新定义了面向 AI Agent 的 Web 执行引擎，其核心管线为 `Network → Live DOM → Semantic Model (APIR) → State → Action`，聚焦四项本质能力：
1. **理解页面**：输出紧凑语义树、文本内容、可交互控件、表单契约与结构化数据；
2. **执行操作**：以符合 Web 事件语义的方式点击、输入、提交、导航或直接调用页面注册的工具（WebMCP）；
3. **维持状态**：安全管理多会话 Cookie、Storage 与受控登录态（Identity Relay）；
4. **访问动态数据**：支持现代 SPA（React/Vue）客户端渲染、异步 `fetch` 与 DOM 状态变更。

### 1.1 硬性工程目标（Linux x86_64 / aarch64）

| 维度 | 目标值 | 说明 |
| :--- | :--- | :--- |
| **核心库体积（`minimal`，默认含 CJK 编码）** | **1.2 – 1.9 MB**（stripped） | `libwebr.so` / `webrd`，动态链接系统 `libc`、`libcurl`、`libz`（关闭 CJK 可再减 ~140 KB） |
| **核心库体积（`portable`，M4 静态便携）** | **2.0 – 2.8 MB**（stripped） | 静态内置精简 HTTP/1.1 + 裁剪 `mbedTLS` + `miniz`，绝对红线 **≤ 3.0 MB** |
| **Tier 0 冷启动延迟** | **< 2 ms** | 会话创建至开始流式解析 HTML（不初始化 QuickJS-NG） |
| **Tier 1 冷启动延迟** | **< 10 ms** | 初始化 `JSRuntime` + 挂载 Web Host API 原型链 |
| **单页面常驻内存（RSS）** | Tier 0: **2–6 MB**；Tier 1: **10–32 MB** | 取决于页面 JS Bundle 大小，受严格硬配额熔断控制 |
| **外部运行时依赖** | **0** | 纯 C11/C17 原生编译，无 C++/JVM/Python/Node/Rust 运行时 |

### 1.2 明确的非目标（Non-Goals）

WebR **不是** Chromium 的通用替代品，v1 阶段明确不做以下能力：
- 完整 CSS 盒模型布局（Flexbox/Grid/Float/Position 精确坐标计算）、字体排版与像素光栅化；
- Canvas 2D / WebGL / WebGPU 像素绘制、音视频解码、WebRTC 媒体流；
- Service Worker、PWA 离线缓存、浏览器插件/扩展系统；
- 反反爬指纹伪装、自动破解 CAPTCHA / Turnstile / Proof-of-Work 验证或绕过网站访问控制。

---

## 2. 总体分层架构

WebR 采用**单源双产物（Single-Core, Dual-Artifact）**设计：全部执行能力收敛在纯 C11 核心库 `libwebr` 中；本地守护进程 `webrd` 仅作为薄控制面封装 `libwebr`，同时 **AIOS** 等宿主系统既可直接链接 `libwebr` 进程内嵌，也可通过 `webrd` 协议编排。

```mermaid
flowchart TB
    subgraph Deliverables["交付与集成形态"]
        LIB["libwebr.a / libwebr.so (C11 ABI + AIOS Host Hooks)"]
        DAEMON["webrd (本地 HTTP/WS 守护进程)"]
    end

    subgraph Orchestration["L4：编排与对外协议层"]
        API["C ABI Facade (webr_engine / session / page / snapshot)"]
        SCHED["Execution Tier Scheduler (Tier 0 / 1 / 2)"]
        ESC["Escalation Handoff Builder"]
    end

    subgraph SemanticAction["L3：语义与交互层"]
        APIR["APIR Projector & Delta Differ"]
        EXT["Extractors (Form / JSON-LD / SSR / RSS / WebMCP)"]
        ACT["Dual-Mode Action Resolver"]
    end

    subgraph Runtime["L2：文档与脚本执行层"]
        DOM["Canonical Live DOM (Lexbor) + Handle Slab"]
        STYLE["Min-Style Visibility Evaluator + Virtual Geometry"]
        JS["QuickJS-NG + Web Host API (P0/P1)"]
        LOOP["Unified Single-Thread epoll Event Loop"]
    end

    subgraph Foundation["L1：网络、状态与宿主隔离层"]
        NET["Transport VTable (curl_multi / portable HTTP+TLS)"]
        STATE["Cookie Jar (RFC 6265) + Partitioned Storage + Identity Relay"]
        MEM["Arena / Slab Allocator + Budget Enforcer"]
        HOST["Pluggable Host / AIOS Governance Hooks & SSRF Guard"]
    end

    DAEMON --> API
    LIB --> API
    API --> SCHED
    SCHED --> APIR
    SCHED --> EXT
    SCHED --> ACT
    SCHED --> ESC
    APIR --> DOM
    APIR --> STYLE
    EXT --> DOM
    ACT --> DOM
    ACT --> JS
    JS <--> DOM
    JS <--> STYLE
    JS --> LOOP
    LOOP --> NET
    DOM --> NET
    NET --> STATE
    NET --> HOST
    DOM --> MEM
    JS --> MEM
```

### 2.1 核心模块边界（严格单向无环 DAG）

| 模块名 | 职责边界 | 允许依赖 |
| :--- | :--- | :--- |
| `webr_base` | Arena/Slab 分配器、动态缓冲、String Slice、HashMap、日志、时间与错误码 | 仅 `libc` / Linux syscalls |
| `webr_net` | URL（封装 Lexbor URL）、HTTP/TLS 传输抽象、Cookie Jar、CORS、SSRF 防护 | `webr_base`, Lexbor `url`/`punycode`, 系统 curl/TLS |
| `webr_dom` | Lexbor HTML/DOM 封装、Generational `webr_node_id_t` 表、Mutation Journal、Min-Style 与虚拟几何 | `webr_base`, Lexbor `html`/`dom`/`css`/`selectors`/`encoding` |
| `webr_loop` | 基于 `epoll`/`eventfd` + 最小堆时间轮的单线程事件循环、Macrotask/Microtask 队列 | `webr_base`, Linux `epoll` |
| `webr_js` | QuickJS-NG 宿主运行时、DOM/Event/Fetch/Storage/WebMCP 绑定、ESM 加载器 | `webr_base`, `webr_dom`, `webr_net`, `webr_loop`, QuickJS-NG |
| `webr_semantic` | APIR 投影、语义折叠、AccName、Delta Diff、JSON-LD/Form/SSR/RSS/WebMCP 提取器 | `webr_base`, `webr_dom`, `yyjson` |
| `webr_action` | Locator 解析、Semantic Action、Browser-like Input 序列、Settlement、Tier 调度与 Escalation | `webr_base`, `webr_dom`, `webr_js`, `webr_semantic`, `webr_net` |
| `webr_api` | `webr.h` 公共 C11 ABI、零拷贝 `webr_snapshot_t` 视图、`webr_host_hooks_t` AIOS 桥接与 Identity Relay | 全部核心模块 |
| `webrd` | 本地 HTTP/1.1 + RFC 6455 WebSocket 服务、JSON-RPC 2.0 路由、Worker 调度与隔离适配 | `webr_api`, `yyjson` |

---

## 3. 进程、并发与生命周期模型

### 3.1 对象层级与所有权

```
webr_engine_t (进程级全局配置、只读策略表、webr_host_hooks_t 宿主钩子、传输层工厂)
  └── webr_session_t (独立上下文：Cookie Jar + Origin Storage + Identity Relay + 独立 epoll 循环)
        └── webr_page_t (逻辑标签页：当前 Document + 历史栈 + 导航状态 + 懒启动 JSRuntime + Action 状态)
              └── webr_document_t (单次导航生命周期：Lexbor HTML Document + Node Handle Table + Min-Style 缓存 + Document Arena)
```

### 3.2 Thread-per-Session 无锁并发原则

QuickJS-NG 的 `JSRuntime` 严格不支持跨线程并发访问，Lexbor 文档树同样面向单线程设计。WebR 确立以下并发契约：

1. **`webr_engine_t` 线程安全**：初始化后配置只读，允许从多线程或 AIOS 多协程调度器并发派生独立的 `webr_session_t`。
2. **`webr_session_t` 及下属 `webr_page_t` 线程亲和（Thread-Confined）**：
   - 单 Session 内所有页面共享同一 `epoll` 事件循环线程（天然保障同源 `localStorage` 与 Cookie Jar 无锁一致）；
   - 不同 Session 之间**零共享可变状态**，可在多核上线性扩展；
   - 外部线程（或 AIOS 调度线程）向运行中 Session 发送取消信号仅通过原子标志 + `eventfd` 唤醒。
3. **跨页导航零泄漏**：每次顶层硬导航销毁旧 `webr_document_t` 并重置关联 `JSContext`（或整套 `JSRuntime`），确保上一页面的闭包、定时器与 DOM 节点 100% 释放。

---

## 4. 内存治理与预算执行（Memory Model）

纯 C11/C17 引擎直面不可信公网网页，采用**四域隔离分配器**保证确定性内存上限与 `O(1)` 回收：

| 内存域 | 分配策略 | 生命周期 | 默认硬限额 |
| :--- | :--- | :--- | :--- |
| **1. Session Heap** | 计数包装堆（支持宿主自定义分配器） | 与 `webr_session_t` 同生死 | Cookie + Storage ≤ **8 MB** |
| **2. Document Arena** | 线性 Bump Arena（64 KB Chunk 链） | 随顶层导航整块 `O(1)` 释放 | DOM + Min-Style + 文本 ≤ **24 MB** |
| **3. JS Runtime Heap** | `JS_NewRuntime2(&webr_js_malloc_funcs, budget)` | 懒创建，跨源导航或重置时销毁 | `JS_SetMemoryLimit` 默认 **32 MB**；`JS_SetMaxStackSize` **512 KB** |
| **4. Scratch / APIR Arena** | 临时 Bump Arena | 单次 `snapshot()` / `act()` 结束后立即重置复用 | 单次投影 ≤ **8 MB** |

### 4.1 统一内存与 CPU 双熔断

- **DOM / 响应体硬上限**：单文档内存超过 `max_document_bytes`（默认 24 MB）或节点数超过 `max_dom_nodes`（默认 100,000），Lexbor 流式解析器立刻中止并返回 `WEBR_ERR_RESOURCE_LIMIT`；
- **QuickJS-NG 双重熔断**：
  - 内存：`JS_NewRuntime2` + `JS_SetMemoryLimit` 拦截超限分配，抛出可捕获 OOM 异常并优雅终止当前任务，绝不拖垮宿主或 AIOS 进程；
  - CPU：`JS_SetInterruptHandler(rt, webr_js_interrupt_cb, page)` 定期检查单次脚本 Wall-clock 预算（默认 5,000 ms）与外部取消信号，彻底免疫 `while(true){}` 死循环挂死。

---

## 5. 三级执行调度器（Execution Tier Scheduler）

WebR 绝不对所有网页盲目启动 JavaScript，而是通过确定性状态机在 **Tier 0 → Tier 1 → Tier 2** 之间按需调度：

```mermaid
stateDiagram-v2
    [*] --> FetchHTML: navigate(url)
    FetchHTML --> Tier0_Parse: HTTP 2xx HTML
    FetchHTML --> Tier0_Structured: RSS / JSON / Sitemap
    FetchHTML --> Tier2_Escalate: HTTP 403/429 + Challenge Marker

    state Tier0_Parse {
        [*] --> LexborStream
        LexborStream --> ExtractSignals: 分析 DOM / Script / Meta / Forms
    }

    Tier0_Parse --> Ready_Tier0: 静态内容完备 & 无 SPA 空壳特征
    Tier0_Parse --> Boot_Tier1: 命中 JS 必需条件 / force_tier=1
    Tier0_Parse --> Tier2_Escalate: 命中强挑战 / Canvas 主体

    Ready_Tier0 --> Boot_Tier1: 动作目标绑定 JS / 调用 eval_js
    Ready_Tier0 --> FetchHTML: Tier 0 表单提交 / 链接导航

    state Boot_Tier1 {
        [*] --> InitQuickJS
        InitQuickJS --> RunScripts: 执行同步/defer/module 脚本
        RunScripts --> DrainLoop: epoll + Microtask + Fetch 收敛
    }

    Boot_Tier1 --> Ready_Tier1: 收敛稳定 & 无致命缺失 API
    Boot_Tier1 --> Tier2_Escalate: 致命缺失 API / 挑战页 / JS 崩溃超阈值

    Ready_Tier1 --> Ready_Tier1: SPA 内交互 (DOM 更新 / pushState)
    Ready_Tier1 --> FetchHTML: 整页跳转
    Ready_Tier1 --> Tier2_Escalate: 交互触发挑战 / OAuth 弹窗 / Canvas
```

### 5.1 Tier 0 → Tier 1 自动晋升判定规则（`WEBR_TIER_AUTO`）

完成 Lexbor 流式解析后，调度器在 **< 0.5 ms** 内评估以下确定性信号：

| 类别 | 触发信号 | 动作 |
| :--- | :--- | :--- |
| **立即晋升 Tier 1** | SPA 空壳特征：可见正文 < 120 字符，且存在 `#root`/`#app`/`#__next`/`#__nuxt`/`[data-reactroot]` 等空挂载容器并伴有 `<script src>` 或 `<script type="module">` | 立即启动 QuickJS-NG 并执行脚本 |
| **立即晋升 Tier 1** | 存在 `<noscript>` 提示“需要启用 JavaScript”且主内容为空，或存在脚本跳转逻辑 | 立即晋升 Tier 1 |
| **按需热晋升（On-Action）** | SSR 页面正文完备（如 Next.js SSR、GitHub、电商详情页） | **首屏停留 Tier 0 极速返回 APIR**；仅读取场景零 JS 开销完成；一旦对无原生 `href`/无纯 HTML `form` 的交互按钮执行 `click`，自动热晋升 Tier 1（Hydrate）后执行动作 |
| **直接触发 Tier 2 升级** | HTTP 状态码或 HTML 特征明确匹配人机验证挑战页（见 RFC-0003 §5.1），或主体交互区为全屏 `<canvas>`/`WebGL` | 停止在当前层，返回 `WEBR_ESC_*` 信号与 Handoff Bundle |

---

## 6. Linux 1–3 MB 二进制体积预算与编译裁剪策略

### 6.1 两套标准构建 Profile（已冻结路线）

| Profile | 交付阶段 | 网络/TLS 策略 | 核心 stripped 目标体积（默认含 CJK 编码） | 硬红线 |
| :--- | :--- | :--- | :--- | :--- |
| **`minimal`（默认）** | **M0 – M3 优先交付** | 动态链接系统 `libcurl.so.4`（`curl_multi_socket_action`）+ `libz.so.1` | `libwebr.so`: **1.25 – 1.80 MB**<br>`webrd`: **1.35 – 1.90 MB** | **≤ 2.0 MB** |
| **`portable`** | **M4 静态便携交付** | 静态内置精简 HTTP/1.1 + 裁剪 `mbedTLS` + `miniz` | `webrd` 单文件：**2.10 – 2.75 MB** | **≤ 3.0 MB** |

### 6.2 `minimal` Profile 模块级体积预算拆解（Linux x86_64 ELF, `-Os` + LTO + stripped）

> 以下预算已计入**默认开启 `WEBR_ENABLE_CJK_ENCODINGS=ON`**（GB18030/GBK、Shift-JIS、EUC-KR）所带来的约 140 KB `.rodata` 编码查表，确保中文与东亚网页开箱即用且依然稳稳落在 2 MB 以内。

| 组件 | 包含内容 | 体积预算（Stripped） | 核心裁剪手段 |
| :--- | :--- | :--- | :--- |
| **QuickJS-NG 核心** | ES2023+ 解释器、RegExp、Promise、Module、Proxy、TypedArray | **420 – 560 KB** | 排除 `quickjs-libc`、`qjs` REPL、Debugger、Bignum；`-Os -flto` |
| **Lexbor 裁剪子集（含 CJK）** | `core`, `tag`, `ns`, `dom`, `html`, `css`（子集）, `selectors`, `url`, `punycode`, `encoding`（Core + CJK） | **500 – 740 KB** | `-DLEXBOR_BUILD_SEPARATELY=ON` 仅链接必要模块；裁剪非必要冷门单字节/旧多字节编码，保留 UTF-8/UTF-16/Latin1/Win1252 + **GB18030/Shift-JIS/EUC-KR**（关闭 CJK 可降至 360–600 KB） |
| **yyjson（精简配置）** | APIR / RPC / JSON-LD 读写 | **45 – 75 KB** | `-DYYJSON_DISABLE_FAST_FP_CONV=1`、`-DYYJSON_DISABLE_UTILS=1`、`-DYYJSON_DISABLE_FILE=1` |
| **`webr_dom` + Min-Style** | 代际句柄表、Mutation Journal、7 属性最小样式求值、虚拟几何桩 | **55 – 90 KB** | 零布局算法、位图压缩样式与状态 |
| **`webr_js` + `webr_loop`** | Web Host API (P0/P1) 绑定表、DOM Wrapper、`epoll` 循环、`MessageChannel` | **110 – 170 KB** | 数据驱动 `JSCFunctionListEntry` 描述符表 |
| **`webr_semantic` + `webr_action`** | APIR 投影（含零拷贝视图）、语义折叠、AccName、Extractors、WebMCP、双模 Action | **85 – 135 KB** | 查表驱动 HTML-AAM 角色映射 |
| **`webr_net` + State** | `curl_multi` 适配器、RFC 6265 Cookie Jar、Origin Storage、SSRF 校验、AIOS Hooks | **60 – 95 KB** | 复用系统 `libcurl`/`libssl`/`libz`，零加密库膨胀 |
| **`webr_api` + `webrd`** | C11 ABI、自研 HTTP/1.1 + RFC 6455 WS 解析器、JSON-RPC 2.0 路由 | **50 – 85 KB** | 无第三方 Web 框架，零拷贝状态机 |
| **合计（`libwebr.so`）** | 不含 `webrd` 服务端 | **~1.28 – 1.86 MB** | **目标锚定 ≤ 1.8 MB（硬门禁 ≤ 2.0 MB）** |
| **合计（`webrd` 可执行文件）** | 静态链接 `libwebr.a` + 守护进程 | **~1.33 – 1.95 MB** | **目标锚定 ≤ 1.9 MB（硬门禁 ≤ 2.1 MB）** |

### 6.3 强制编译与链接优化策略（GCC / Clang on Linux）

```text
编译旗标（Release Size Profile）：
  -std=c11 -Os -flto=auto
  -ffunction-sections -fdata-sections
  -fvisibility=hidden -fno-unwind-tables -fno-asynchronous-unwind-tables
  -fno-math-errno -fmerge-all-constants
  -fstack-protector-strong -D_FORTIFY_SOURCE=2

链接旗标：
  -Wl,--gc-sections -Wl,--as-needed -Wl,--icf=safe (lld)
  -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack
  -Wl,--version-script=webr.map   # libwebr.so 仅导出 webr_* 公开符号

后处理：
  strip --strip-all --remove-section=.comment --remove-section=.note.gnu.gold-version
```

> **体积纪律**：严禁使用 UPX 等加壳压缩工具伪造体积；所有门禁指标均为真实未加壳的 stripped ELF 字节数。

---

## 7. 安全治理与 AIOS 协同隔离模型（解耦 Landlock）

WebR 作为可独立运行、也可作为 **AIOS** 原生 Web 执行子系统嵌入的微引擎，明确区分**引擎内强制防线**与**外部 OS/AIOS 托管隔离**两层职责，**不硬依赖 Linux Landlock**，避免与 AIOS 自身的沙箱、能力代理（Capability Broker）或虚拟文件系统产生嵌套冲突。

### 7.1 引擎内强制防线（全模式始终生效）

1. **网络层 SSRF 与协议防护**：
   - 仅允许 `http://` 与 `https://`（及纯内存 `about:blank` / 受限 `data:`），彻底禁用 `file://`、`gopher://`、`ftp://`；
   - **DNS 解析后 IP 校验与连接钉扎**：连接前校验解析出的全部 IPv4/IPv6 地址，默认拦截环回（`127.0.0.0/8`, `::1`）、私网（`10.0.0.0/8`, `172.16.0.0/12`, `192.168.0.0/16`, `fc00::/7`）、链路本地与云元数据端点（`169.254.0.0/16`, `fe80::/10`），并将校验后的 IP 钉扎到连接中防 DNS Rebinding；
   - 重定向每一跳重新校验 SSRF，跨源重定向强制剥离 `Authorization`/`Cookie`。
2. **零本地能力泄漏的 JS 沙箱**：
   - QuickJS-NG 彻底不挂载 `qjs:os`、`qjs:std` 及任何文件系统/子进程接口；
   - 严格执行内存上限、栈深度上限、指令中断超时与高精度时钟降精度（100 µs）。
3. **无磁盘依赖的纯净核心**：
   - `libwebr` 默认**零主动文件写入**（Cookie/Storage 全内存运行，持久化完全由宿主/AIOS 通过状态导入导出或钩子控制），天然适配只读根文件系统与无状态 AIOS 沙箱。

### 7.2 AIOS 协同与可插拔隔离接口（`webr_host_hooks_t`）

为了无缝融入 **AIOS**（由 AIOS 统一负责 Agent 沙箱边界、权限审批、外网策略代理、凭据托管与全局可观测性），`webr_engine_t` 提供一级可插拔宿主治理钩子表 `webr_host_hooks_t`（完整签名见 [RFC-0004 §3.2](./RFC-0004-network-state-protocol.md)）：

| 宿主钩子（`webr_host_hooks_t`） | AIOS 集成场景 | 独立运行默认实现 |
| :--- | :--- | :--- |
| **`policy_check_url`** | AIOS 网络策略引擎按 Agent 身份/租户动态放行或阻断目标 URL/IP | WebR 内置 SSRF 黑名单校验 |
| **`transport_override`** | 所有外网请求经由 AIOS 网络代理 / 审计网关发出，WebR 自身甚至无需直接外网权限 | 使用内置 `curl_multi` / `portable` 传输层 |
| **`resolve_identity`** | AIOS 凭据保险库（Credential Vault）按需向白名单 Origin 注入受管 Cookie / Bearer Token，凭据永不进 LLM | 使用 Session 内静态 Identity Grants |
| **`confirm_action`** | 命中 WebMCP `consequentialHint=true` 或敏感表单提交时，回调 AIOS 权限仲裁器/人机确认流 | 返回 `WEBR_STATUS_CONFIRMATION_REQ` 交由上层显式确认 |
| **`persist_state`** | 将 Session 状态无缝对接至 AIOS 统一持久化存储或分布式会话总线 | 纯内存 + 显式 `export_state` / `import_state` |
| **`sandbox_enter`** | AIOS 或外部部署方注入自定义沙箱初始化逻辑（如 cgroup / namespace / 定制 BPF） | 独立 `process` 模式下默认仅启用 `PR_SET_NO_NEW_PRIVS` + `RLIMIT_*` + 可选 `seccomp-bpf` |
| **`on_telemetry`** | 将网络请求、WebMCP 调用、Tier-2 升级与 JS 异常实时推送至 AIOS 审计总线 | 无操作（仅记录在页面 `diagnostics`） |

### 7.3 不可逾越的合规边界

- WebR **绝不**内置 CAPTCHA 破解、反自动化验证绕过、浏览器指纹伪造或跳过网站访问控制的逻辑；
- 所有外部网页内容与 `untrustedContentHint` 工具输出在 APIR 中均带有明确的非信任来源标记（`content_origin`），协助 AIOS 与上游 Agent 防范间接提示词注入（Indirect Prompt Injection）；
- 遇强人机挑战、Canvas 主体应用或复杂弹窗 OAuth，必须按标准 Tier-2 协议升级交由真实浏览器处理。
