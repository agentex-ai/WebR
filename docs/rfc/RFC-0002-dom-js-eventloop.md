# RFC-0002：双层 DOM 引擎、最小样式与虚拟几何、QuickJS-NG 桥接与统一事件循环

- **RFC 编号**：0002
- **标题**：Dual-Layer DOM, Zero-Layout Style & Virtual Geometry, QuickJS-NG C11 Bridge & Unified `epoll` Event Loop
- **状态**：Frozen v1.0-rc1
- **关联文档**：[RFC-0001](./RFC-0001-core-architecture.md) · [RFC-0003](./RFC-0003-semantic-apir-action.md) · [RFC-0004](./RFC-0004-network-state-protocol.md)

---

## 1. 为什么必须采用“双层 DOM”而不是“解析期折叠”？

直接将 HTML 解析并折叠成精简 `AgentNode` 看似省内存，但在现代 SPA 场景下存在致命陷阱：
1. **React 18 / Next.js / Vue 3 Hydration 契约**：框架在客户端接管 SSR HTML 时，会逐节点遍历 `firstChild` / `nextSibling` / `childNodes`，并重度依赖看似无语义的 `<div>` 容器以及 `<!--$-->`、`<!--/-->`、`<!--[-->` 等**注释锚点（Comment Nodes）**和相邻文本节点边界。一旦解析阶段删除或折叠这些节点，Hydration 会立刻抛出 Mismatch 错误并销毁重建整棵页面树。
2. **CSS 选择器与 DOM Mutation 语义**：`document.querySelector(".card > div > button")`、委托监听器冒泡路径、`MutationObserver` 均要求原始父子层级完整无缺。

### 1.1 双层 DOM 架构定义

```mermaid
flowchart LR
    HTML["HTML 字节流"] --> LXB["Layer 1: Canonical Live DOM (Lexbor DOM 树)"]
    LXB <--> SLAB["Generational Node Handle Table (webr_node_id_t)"]
    SLAB <--> JS["QuickJS-NG DOM Wrappers (Node / Element / EventTarget)"]
    LXB --> STYLE["Min-Style Visibility & Virtual Geometry Cache"]
    SLAB --> JOURNAL["Mutation Journal (dom_epoch++)"]
    LXB --> PROJ["Layer 2: APIR Semantic Projector (按需惰性投影)"]
    STYLE --> PROJ
    SLAB --> PROJ
    PROJ --> APIR["Compact AgentNode Graph (含 source_node: webr_node_id_t)"]
```

- **Layer 1（Canonical Live DOM）**：由 Lexbor 的 WHATWG HTML5 流式解析器与 `lxb_dom_node_t` 树作为唯一真相源，100% 保留标签修复、Foster Parenting、SVG/MathML 命名空间、Comment 锚点与精确节点顺序。
- **Layer 2（Projected APIR / Agent DOM）**：不常驻内存、不参与 JS 修改；仅在宿主调用 `snapshot()` 或 `act()` 时，基于 Live DOM + Min-Style 可见性缓存按需投影生成紧凑的 `AgentNode` 视图（详述于 [RFC-0003](./RFC-0003-semantic-apir-action.md)），并保留回指 `webr_node_id_t` 的强校验句柄。

---

## 2. Canonical Live DOM 与代际句柄表（C11 内存布局）

### 2.1 64 位稳定节点句柄（`webr_node_id_t`）

为了在 C11 环境中彻底消除悬挂指针（UAF）与 ABA 复用问题（例如 Agent 持有旧快照中的 `n42`，但页面 JS 已删除并重用了该内存地址），所有跨层引用（APIR `ref`、Action Locator、Mutation 记录）统一使用 64 位代际句柄：

```c
/* 64-bit generational handle:
 * [63:48] doc_seq   (16-bit) — 文档序号，防止跨导航误用旧页节点
 * [47:32] gen       (16-bit) — 槽位代际计数，节点销毁后自增
 * [31:0]  slot_idx  (32-bit) — webr_node_slot_t 数组下标（0 为无效空句柄）
 */
typedef uint64_t webr_node_id_t;

#define WEBR_NODE_ID_NULL ((webr_node_id_t)0)
```

### 2.2 节点扩展槽（`webr_node_slot_t`）

Lexbor 的 `lxb_dom_node_t` 自带 `void *user` 字段，可直接指向对应槽位（或存储 1-based `slot_idx`）。槽位数组采用分块 Slab 分配（每块 4096 槽位，避免 `realloc` 导致指针失效）：

```c
typedef struct webr_event_listener webr_event_listener_t;

typedef struct webr_node_slot {
    lxb_dom_node_t        *lxb_node;      /* 底层 Lexbor 节点指针，释放后置 NULL */
    void                  *js_wrapper;    /* 指向 QuickJS JSObject*（由双态 GC 协作管理） */
    webr_event_listener_t *listeners;     /* 该节点注册的事件监听器单链表 */
    char                  *dirty_value;   /* <input>/<textarea> 运行时修改值（区分于 HTML attribute） */
    uint32_t               dirty_val_len;
    uint32_t               style_epoch;   /* 缓存的最小样式对应全局 style_epoch */
    uint32_t               flags;         /* 位标志：IN_TREE / DIRTY_CHECKED / CHECKED / HAS_CLICK_LISTENER / VISIBILITY_BITS */
    uint16_t               gen;           /* 代际号 */
    uint16_t               cached_style;  /* 压缩编码的 7 项最小可见性样式位图 */
} webr_node_slot_t;
```

**关键设计细节**：
- **`dirty_value` / `dirty_checked` 与 HTML 属性分离**：用户在 `<input value="foo">` 中输入 `"bar"` 后，`input.value` 变为 `"bar"`，而 `input.getAttribute("value")` 仍保持 `"foo"`，`<form>.reset()` 时回退到 attribute。将该状态独立存储在 `webr_node_slot_t` 中，可准确支持受控表单组件。
- **零额外遍历识别交互节点**：`flags` 中的 `WEBR_NF_HAS_CLICK_LISTENER` 在 `addEventListener("click"|"pointerdown"|"mousedown", ...)` 或解析内联 `onclick` 属性时立即置位，供 RFC-0003 语义折叠算法在 `O(1)` 时间内判断一个 `<div>` 是否可点击，避免误折叠。

### 2.3 Mutation Journal 与 `dom_epoch`

每个 `webr_document_t` 维护单调递增计数器 `uint64_t dom_epoch` 与 `uint32_t style_epoch`：
- 任何 DOM 树变更（`appendChild`、`removeChild`、`insertBefore`、`setAttribute`、`removeAttribute`、`textContent`/`nodeValue` 修改、`innerHTML` 片段解析）均通过统一内部入口 `webr_dom_mutate_*()` 执行；
- 统一入口自动完成 4 件事：
  1. 递增 `dom_epoch`；若变更了 `id`/`class`/`style`/`hidden`/`disabled`/`<style>` 文本，同时递增 `style_epoch`；
  2. 维护子树的 `WEBR_NF_IN_TREE` 标志与 JS Wrapper 生命周期切换（见 §4.1）；
  3. 向激活的 `MutationObserver` 队列追加 `MutationRecord`；
  4. 向环形 **Mutation Journal**（默认保留最近 2048 条原子事件，溢出时自动标记 `journal_overflow = true` 退化为全量快照）写入轻量日志条目，供 APIR 增量 Diff（RFC-0003 §2.3）零开销消费。

### 2.4 字符编码裁剪策略（默认开启 CJK）

Lexbor 的 `encoding` 模块默认内建 40 余种 WHATWG 传统编码查表（约 350–500 KB `.rodata`）。WebR 采用以下已冻结的默认构建策略：
- **默认编译开启 `WEBR_ENABLE_CJK_ENCODINGS=ON`**：内置核心通用编码（UTF-8、UTF-16LE/BE、ISO-8859-1、Windows-1252）**以及东亚高频编码（GB18030 / GBK、Shift-JIS、EUC-KR）**，全面覆盖中文、日文、韩文及全球主流站点（相比完整 40+ 编码表仍节省 ~220–300 KB，同时保证国内与东亚政企/电商/老旧 SSR 站点无乱码）；
- **极致裁剪开关**：支持在仅面向英文/UTF-8 场景的定制构建中显式传入 `-DWEBR_ENABLE_CJK_ENCODINGS=OFF`（可再减少 ~140 KB）；
- 遇极冷门未内置编码（如 `ISO-8859-7`、`IBM866` 等）时，自动回退 UTF-8 替换字符并在 `diagnostics` 中记录 `encoding_fallback`。

---

## 3. 零布局最小样式求值与虚拟几何桩

WebR 彻底放弃盒模型布局（Flexbox、Grid、Float、字体度量、换行折行），但为了保证 **语义正确性（不向 Agent 暴露隐藏节点）** 与 **SPA 兼容性（脚本查询几何与视口不崩溃）**，必须实现两个极轻量子系统（合计 < 35 KB 代码）。

### 3.1 最小样式子集（Min-Style Visibility Evaluator）

仅解析与求值 **7 个影响可见性与可交互性的 CSS 属性**，其余上百个视觉属性（颜色、阴影、渐变、字体、边距等）在词法阶段直接丢弃，不进入内存：

| CSS 属性 / HTML 状态 | 压缩存储编码 | 对 APIR 与交互的影响 |
| :--- | :--- | :--- |
| `display` | 3 bits（`none` / `contents` / `block` / `inline` / `other`） | `none` 阻断整棵子树可见性与可交互性；`contents` 使自身折叠但保留子节点 |
| `visibility` | 2 bits（`visible` / `hidden` / `collapse`） | `hidden`/`collapse` 隐藏自身，但后代显式 `visibility: visible` 可恢复可见（严格遵循 CSS 继承语义） |
| `opacity` | 1 bit（`is_zero`：`opacity == 0`） | `opacity: 0` 标记半透明隐藏（结合 `sr-only` 类启发式区分屏幕阅读器文本） |
| `pointer-events` | 1 bit（`none` / `auto`） | `none` 禁止直接作为交互命中目标 |
| `content-visibility` | 1 bit（`hidden` / `visible`） | `hidden` 跳过子树可见性 |
| `cursor` | 1 bit（`pointer` / `other`） | 辅助判定可点击的非语义 `<div>`/`<span>` |
| HTML 语义隐藏 | `[hidden]`、`aria-hidden="true"`、`inert`、`<template>`/`<script>`/`<style>`/`<noscript>` | 立即剪枝，不进入 APIR 交互树 |

**样式表收集与预算控制**：
- 支持内联 `style="..."` 属性、文档内 `<style>` 标签，以及（`load_stylesheets = true` 时，默认在 Tier 1 开启）同源 `<link rel="stylesheet">`；
- 单个 CSS 样式表流式解析大小上限默认 512 KB（总规则上限 16,384 条），仅保留含上述 7 个属性声明的规则并构建按 `tag` / `#id` / `.class` 分桶的倒排索引，避免全量 `O(N×M)` 选择器扫描；
- 利用 Lexbor `selectors` 模块仅对桶候选规则做级联匹配（`!important` → 内联 → ID/Class/Tag 特异性 → 源码顺序），结果缓存至 `webr_node_slot_t.cached_style` 并绑定 `style_epoch`。

### 3.2 确定性虚拟几何桩（Virtual Geometry Stubs）

现代 SPA（Floating UI、Radix UI、Headless UI、MUI、Ant Design、TanStack Virtual、懒加载图片）在渲染后会同步读取元素尺寸与观察器。WebR 提供**基于可见性的确定性合成几何契约**：

1. **虚拟视口（Virtual Viewport）**：默认 `innerWidth = 1280`, `innerHeight = 800`, `devicePixelRatio = 1`, `screen.width = 1280`, `screen.height = 800`（可配置）。
2. **`getBoundingClientRect()` / `offsetWidth` / `offsetHeight` / `clientWidth` / `clientHeight`**：
   - 若元素不在文档树中（`!IN_TREE`）或计算样式为 `display: none`：返回全 `0` 矩形 `{x:0, y:0, width:0, height:0, top:0, left:0, right:0, bottom:0}`（兼容大量框架通过 `el.offsetParent === null || el.offsetWidth === 0` 判断可见性的逻辑）；
   - 若元素可见：返回非零合成矩形（块级默认 `width: 1000, height: 40`，按钮/输入框 `width: 120, height: 32`，行内文本按字符数估算 `width = clamp(len * 8, 8, 1000), height = 20`，`top` 按文档流序递增），`offsetParent` 指向 `document.body`。
3. **`window.getComputedStyle(el)`**：返回实时代理对象，对 7 个受支持属性返回真实最小样式求值结果，对其余常见查询属性（`position`, `overflow`, `zIndex`, `boxSizing`, `transform`）返回标准 CSS 初始值，永不返回 `undefined`。
4. **`IntersectionObserver`**：注册 `observe(target)` 后，在下一微任务/虚拟帧推送 `IntersectionObserverEntry`（可见则 `isIntersecting: true, intersectionRatio: 1.0`；`display: none` 则 `false`），确保懒加载模块与无限滚动列表自动拉取数据。
5. **`ResizeObserver`**：注册 `observe(target)` 后，在下一虚拟帧派发包含虚拟几何尺寸的 `ResizeObserverEntry`。
6. **`window.matchMedia(query)`**：轻量解析常用媒体查询（`min-width`/`max-width`、`prefers-color-scheme: light`、`prefers-reduced-motion: reduce`、`pointer: fine`），返回完整 `MediaQueryList`。

---

## 4. QuickJS-NG C11 桥接与 GC 所有权模型

在纯 C 中将 DOM 树绑定到带引用计数+环回收的 QuickJS-NG，最隐蔽的致命缺陷是**DOM 节点与 JS Wrapper 之间的生命周期撕裂与循环引用泄漏**。本节确立唯一且无泄漏的所有权不变量。

### 4.1 双态所有权不变量（Two-State Ownership Invariant）

1. **唯一 Wrapper 原则（Identity Preservation）**：同一 `lxb_dom_node_t` 多次查询（`document.getElementById('a') === document.querySelector('#a')`）必须返回同一 `JSValue`，`webr_node_slot_t.js_wrapper` 缓存当前存活的 `JSObject*`。
2. **状态 A：节点在 Document 树内（`IN_TREE == 1`）**：
   - 底层 `lxb_dom_node_t` 内存由 `lxb_html_document_t` 所有；
   - **无自定义 JS 展开属性（Expando）且无 JS 事件监听器**：`slot->js_wrapper` 仅保存弱指针；QuickJS 回收 Wrapper 时触发 `JSClassDef.finalizer`，仅将 `slot->js_wrapper = NULL`，**不释放**底层 Lexbor 节点；下次访问惰性重建 Wrapper。
   - **带有 JS 监听器或动态 Expando（尤其是 React 挂载的 `__reactFiber$`/`__reactProps$` 私有属性）**：Document 根对象通过 QuickJS 的 `JSClassDef.gc_mark` 钩子将所有 `IN_TREE && HAS_JS_STATE` 的存活 Wrapper 标记为可达（Reachable），彻底防止 React 组件状态被过早 GC 清除。
3. **状态 B：节点脱离 Document 树（`IN_TREE == 0`）**：
   - Document 停止 `gc_mark` 该节点，其游离连通分量生命周期完全交由 QuickJS 引用计数与循环 GC 管理；
   - 游离父节点的 `gc_mark` 递归标记子树内全部 Wrapper 与关联监听器以正确拆环；当整个游离树不可达时，顶层 Wrapper 的 `finalizer` 统一释放关联 Lexbor 游离节点并递增槽位 `gen`。
4. **文档卸载（Teardown）**：关闭页面或跨页导航时，先释放 `JSRuntime`（确保全部 JS `finalizer` 安全清空 `js_wrapper`），再一次性销毁 Lexbor Document 与 Document Arena，从结构上杜绝悬空访问。

### 4.2 类层次、ClassID 与 Atom 预驻留

- **ClassID 表**：在 `JSRuntime` 初始化时通过 `JS_NewClassID(rt, &class_ids[K])` 注册完整继承链：
  `EventTarget` → `Node` → `Document` / `DocumentFragment` / `Text` / `Comment` / `Element` → `HTMLElement` → `HTMLInputElement` / `HTMLTextAreaElement` / `HTMLSelectElement` / `HTMLOptionElement` / `HTMLFormElement` / `HTMLButtonElement` / `HTMLAnchorElement` / `HTMLScriptElement` / `HTMLTemplateElement` / `HTMLIFrameElement`；外加 `Window`, `Event`（`UIEvent`/`MouseEvent`/`PointerEvent`/`KeyboardEvent`/`InputEvent`/`CustomEvent`/`FocusEvent`）, `URL`, `URLSearchParams`, `Headers`, `Request`, `Response`, `AbortController`, `AbortSignal`, `FormData`, `MutationObserver`, `MessageChannel`, `MessagePort`, `Storage`, `Location`, `History`, `ModelContext`（WebMCP）。
- **Atom 预驻留（`webr_atoms_t`）**：启动 `JSContext` 时一次性将高频属性名（约 120 个字符串）驻留为 `JSAtom`，消除热路径哈希开销。
- **Unhandled Promise Rejection 捕获**：注册 `JS_SetHostPromiseRejectionTracker`，将未捕获异步异常记录进页面 `diagnostics.js_errors` 并触发 `window.onunhandledrejection`，不中断事件循环推进。

---

## 5. Linux `epoll` 单线程统一事件循环（HTML5 Task Model）

QuickJS-NG 本身不含事件循环（仅提供被动的微任务执行函数 `JS_ExecutePendingJob`）。WebR 在 `webr_loop` 模块中基于 Linux `epoll` 构建严格符合 WHATWG HTML5 规范的单线程统一事件循环。

### 5.1 底层内核原语映射

单个 `webr_session_t` 持有一个 `epoll_fd`，统一复用 4 类事件源，零忙轮询、零锁竞争：

| 事件源 | Linux 内核原语 | 用途 |
| :--- | :--- | :--- |
| **异步网络 I/O** | 非阻塞 socket fd（通过 `curl_multi_socket_action` 或原生 socket 注册到 `epoll_fd`） | `fetch`、外链 `<script>`/`<link>`、WebSocket、页面导航流式传输 |
| **精确定时器** | 最小二叉堆（Min-Heap Timer Wheel）+ `epoll_wait` 动态超时 | `setTimeout`、`setInterval`、虚拟 rAF (16 ms 节拍)、请求超时、Settlement 窗口 |
| **内部即时宏任务** | 内存 FIFO 队列（非空时令 `epoll_wait` timeout = 0） | `MessageChannel.port1.postMessage`、`queueTask`、已就绪事件派发 |
| **外部控制唤醒** | `eventfd`（`EFD_NONBLOCK \| EFD_CLOEXEC`） | `webrd` 主线程或 AIOS 调度器发送取消/关闭/新指令唤醒信号 |

### 5.2 HTML5 Event Loop 单轮（Turn）精确调度算法

```text
function webr_loop_step(session, deadline_ms):
    1. 检查硬预算：若当前时间 >= deadline_ms 或 session->cancel_flag 置位，立即退出。
    2. 选取至多 1 个最高优先级就绪 Macrotask（按队列优先级）：
       [P0] 宿主注入的用户交互任务（Action）
       [P1] MessageChannel / postMessage 任务（React 18+ Scheduler 关键路径）
       [P2] 已完成的网络 I/O 回调（fetch 响应头/数据块、外链脚本到达）
       [P3] 到期的 Timer（setTimeout / setInterval）与虚拟 rAF 帧回调
    3. 若取到 Macrotask：
       a) 执行该 Macrotask（可能触发 JS 回调）
       b) 执行 Microtask Checkpoint（强制排空）：
          loop (max_steps = 10000):
              - while JS_ExecutePendingJob(rt, &ctx) > 0:
                  处理异常 -> 记录到 diagnostics
              - if 存在待投递的 MutationObserver 记录:
                  派发 MutationObserver 回调（回调可能再产生 Promise 微任务）
                  continue loop
              - break
    4. 若无任何立即可执行的 Macrotask：
       - 检查收拢条件（Settlement / NetworkIdle / DOM Stable）是否满足；若满足则返回 READY。
       - 计算下一到期 Timer 与 deadline_ms 的最小差值作为 timeout_ms。
       - 调用 epoll_wait(epoll_fd, events, 64, timeout_ms)，将就绪网络/控制事件入队对应 Macrotask 队列。
```

### 5.3 为什么 `MessageChannel` 是 P0 刚需？

React 18+ 的 `scheduler` 优先使用 `MessageChannel` + `port.postMessage(null)` 调度并发渲染切片以避开 `setTimeout(..., 0)` 的 4 ms 嵌套钳制。在 WebR 中实现完整合规的 `MessageChannel` / `MessagePort`（含最小结构化克隆）仅需约 150 行 C11 代码，零 FD 消耗，直接走内存 P1 宏任务队列，单次调度延迟 < 5 µs。

### 5.4 ESM `<script type="module">` 与脚本执行时序

- **经典脚本**：支持 `async`、`defer`、同步阻断解析（暂停 Lexbor 流式喂入直至同步脚本执行完毕）；
- **ES Modules**：`<script type="module">` 默认按 `defer` 行为在解析完成后、`DOMContentLoaded` 前执行；通过 QuickJS-NG `JS_SetModuleLoaderFunc2`（支持 `importmap` 与 JSON import attributes）先并发预取静态 `import` 依赖图至内存模块表，再移交 QuickJS-NG 编译链接执行，避免阻塞 `epoll` 循环。

---

## 6. Web Host API 优先级矩阵与 React / Vue 专项兼容

### 6.1 分级实现矩阵

| 优先级 | API 模块 | 核心成员与最小合规要求 |
| :--- | :--- | :--- |
| **P0（M2 必选）** | **核心全局与环境** | `window` (`self`, `globalThis`), `document`, `location`, `navigator` (`userAgent`, `language`, `languages`, `cookieEnabled`, `platform`), `console`, `performance.now()`, `atob`/`btoa`, `structuredClone` |
| **P0（M2 必选）** | **DOM 树与属性** | `createElement`/`createElementNS` (HTML+SVG)/`createTextNode`/`createComment`/`createDocumentFragment`, `appendChild`/`insertBefore`/`removeChild`/`replaceChild`/`cloneNode`, `parentNode`/`parentElement`/`childNodes`/`children`/`firstChild`/`lastChild`/`nextSibling`/`previousSibling`/`contains`/`isConnected`, `getAttribute`/`setAttribute`/`removeAttribute`/`hasAttribute`/`attributes`/`dataset`/`id`/`className`/`classList`, `textContent`/`innerText`/`innerHTML`/`outerHTML`, `tagName`/`nodeName`/`nodeType`/`nodeValue` |
| **P0（M2 必选）** | **选择器查询** | `querySelector`, `querySelectorAll`, `getElementById`, `getElementsByTagName`, `getElementsByClassName`, `matches`, `closest`（全部直连 Lexbor `selectors`） |
| **P0（M2 必选）** | **事件系统** | `EventTarget` (`addEventListener`/`removeEventListener`/`dispatchEvent`, 支持 `capture`/`once`/`passive`/`signal`), 完整 Capture → Target → Bubble、`composedPath()`, `stopPropagation()`, `stopImmediatePropagation()`, `preventDefault()`, `isTrusted`, 内联 `on*` 属性自动绑定 |
| **P0（M2 必选）** | **异步与调度** | `Promise`, `queueMicrotask`, `setTimeout`/`clearTimeout`, `setInterval`/`clearInterval`, `MessageChannel`/`MessagePort`, `requestAnimationFrame`/`cancelAnimationFrame` |
| **P0（M2 必选）** | **网络与编解码** | `fetch`, `Headers`, `Request`, `Response` (`.text()`, `.json()`, `.arrayBuffer()`, `.bytes()`, `.blob()` 最小实现, `.clone()`), `AbortController`/`AbortSignal`, `URL`/`URLSearchParams`, `TextEncoder`/`TextDecoder` (UTF-8) |
| **P0（M2 必选）** | **表单与历史** | `HTMLInputElement` (原生 `value`/`checked` getter/setter), `HTMLFormElement` (`elements`, `submit()`, `requestSubmit()`, `reset()`), `FormData`, `History` (`pushState`/`replaceState`/`back`/`forward`/`state`), `popstate` / `hashchange` 事件 |
| **P1（M2–M3）** | **观察器与样式桩** | `MutationObserver` (`childList`, `attributes`, `characterData`, `subtree`, `attributeOldValue`, `attributeFilter`), `IntersectionObserver`（虚拟桩）, `ResizeObserver`（虚拟桩）, `getComputedStyle`, `getBoundingClientRect`, `matchMedia`, `DOMParser`, `XMLHttpRequest`（复用 `fetch` 传输，兼容老库/Axios） |
| **P1（M2–M3）** | **存储与 Cookie** | `localStorage`, `sessionStorage`（按 Origin 严格隔离，支持 `StorageEvent`）, `document.cookie`（与 RFC 6265 Cookie Jar 双向同步，屏蔽 `HttpOnly`） |
| **P1（M2–M3）** | **WebMCP & Crypto** | `document.modelContext` + `navigator.modelContext` 兼容别名（`registerTool`/`unregisterTool`/`provideContext`）, `crypto.getRandomValues` + `crypto.randomUUID`（Linux `getrandom()`） |
| **P2（M3+ 按需）** | **流与实时通道** | `ReadableStream`（支持 SSE / 流式读取）, `WebSocket`（客户端 RFC 6455，复用 `epoll`）, `EventSource`（SSE）, `CustomElements` 最小支持, `Blob`/`File` |
| **P3（低优/升级）** | **重型浏览器能力** | `IndexedDB`, `Shadow DOM` 深度插槽分发, `SubtleCrypto` 完整套件, `ServiceWorker`, `WebWorker`, `Canvas2D`/`WebGL` → **命中核心依赖时触发 Tier-2 升级信号** |

### 6.2 React 17/18 与 Vue 3 专项兼容契约

1. **受控输入框 Native Value Setter**：填写输入框时调用原生原型 setter（等同 `Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value').set`）同步更新 `slot->dirty_value`，再派发 `bubbles: true` 的 `InputEvent("input")`（见 RFC-0003 §4.2）。
2. **`document.activeElement` 与焦点流**：维护单文档唯一焦点槽位 `active_node_id`，严格派发 `blur`/`focusout` 与 `focus`/`focusin`。
3. **`<template>.content`**：完整暴露独立 `DocumentFragment` 并支持 `cloneNode(true)`，满足 Vue 3 模板克隆。
4. **SVG 命名空间元素**：`createElementNS("http://www.w3.org/2000/svg", ...)` 完整支持 `classList`/`setAttribute`。
5. **委托反向引用**：确保 `node.ownerDocument.defaultView === window`、`document.documentElement` 与 `document.body` 始终一致非空。
6. **API 缺口遥测**：未实现 API 探测统一计入 `diagnostics.missing_api_hits`，供调度器量化判定是否需升级 Tier 2。
