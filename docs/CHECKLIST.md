# WebR 工程实施 Checklist

> **说明**：本清单由已冻结的 [WebR v1.0-rc1 RFC 套件](./rfc/README.md) 拆解而成，与 [ROADMAP.md](./ROADMAP.md) 一一对应。每项任务均标注来源 RFC 章节与明确验收标准，可直接用于 Sprint 拆单与进度跟踪。

---

## 阶段 M0：构建基线、头文件冻结与体积实测（1 – 2 周）

### 0.1 仓库与 CMake 构建系统（RFC-0001 §2.1, §6）
- [x] 初始化目录结构：`include/webr/`、`src/{base,net,dom,loop,js,semantic,action,api,daemon}/`、`third_party/`、`tests/{unit,fixtures,diff,fuzz}/`、`cmake/`
- [x] 编写根 `CMakeLists.txt`（严格 `-std=c11`，禁用 C++ 编译器与 `libstdc++`）
- [x] 配置 Release Size 编译/链接旗标：`-Os -flto=auto -ffunction-sections -fdata-sections -fvisibility=hidden -fno-unwind-tables -Wl,--gc-sections -Wl,--as-needed -Wl,-z,relro,-z,now`
- [x] 添加构建选项：`WEBR_PROFILE=minimal|portable`、`WEBR_ENABLE_CJK_ENCODINGS=ON`（默认开启）、`WEBR_ENABLE_SQLITE=OFF`、`WEBR_ENABLE_SANITIZERS=OFF`
- [x] 编写符号版本脚本 `cmake/webr.map`，强制 `libwebr.so` 仅导出 `webr_*` 公开符号

### 0.2 第三方核心依赖集成与裁剪（RFC-0001 §6.2, RFC-0002 §2.4）
- [x] 集成 **QuickJS-NG**（v0.19.0），仅编译核心库（4 源文件），排除 `quickjs-libc`、`qjs` CLI、Debugger 与 Bignum
- [x] 集成 **Lexbor**（v3.0.1 模块化裁剪），仅链接 `core`, `tag`, `ns`, `dom`, `html`, `css`（仅 selectors 所需）, `selectors`, `url`, `punycode`（含 ~3 KB 轻量 IDNA 桥接替代 756 KB Unicode 表）, `encoding`
- [x] 实现 Lexbor `encoding` 模块非破坏裁剪配置：保留 UTF-8、UTF-16LE/BE、ISO-8859-1/Windows-1252，并在 `WEBR_ENABLE_CJK_ENCODINGS=ON` 时保留 GB18030/GBK、Shift-JIS、EUC-KR 解码表，剔除其余冷门传统编码表
- [x] 集成 **yyjson**（0.13.0），启用 `-DYYJSON_DISABLE_FAST_FP_CONV=1 -DYYJSON_DISABLE_UTILS=1 -DYYJSON_DISABLE_FILE=1 -DYYJSON_DISABLE_INCR_READER=1 -DYYJSON_DISABLE_NON_STANDARD=1`

### 0.3 公共头文件与基础层（RFC-0001 §4, RFC-0004 §3.2）
- [x] 落盘 `include/webr/webr.h` v1.0 头文件（不透明句柄、状态码、`webr_host_hooks_t`、双轨 `webr_snapshot_t` + `*_json`、`epoll` 嵌入接口）
- [x] 实现 `webr_base`：Bump Arena（64 KB Chunk 链）、分块 Slab 分配器、`webr_budget_t` 字节计数熔断、动态缓冲 `webr_buf_t`、字符串切片、Robin-Hood 哈希表、单调时钟与结构化错误存储
- [x] 产出可链接的 `libwebr.so`、`libwebr.a` 与 `webrd` 二进制

### 0.4 M0 出口门禁（RFC-0005 §2, §5）
- [x] 搭建 Linux 体积与 ABI 校验脚本 `scripts/check_size.sh`：自动执行 `strip --strip-all`、`size -A`、Top-20 符号排序（`nm --size-sort`）、`ldd` 零 C++ 依赖校验与 `nm -D` 符号导出白名单校验
- [x] 搭建 ASan + UBSan + LSan Debug 构建目标（`-DWEBR_ENABLE_SANITIZERS=ON`）
- [x] **门禁通过**：Linux x86_64 实测全链路静态链接（QuickJS-NG + Lexbor Core/CJK + yyjson + 完整 M1 代码，含 glibc 2.35 非 RELR `.rela.dyn` 222 KB）`libwebr.so` = **1.614 MiB**、`webrd` = **1.599 MiB**，31 个 `webr_*` 符号 0 泄漏

---

## 阶段 M1：Tier 0 完整闭环 — 网络、状态、APIR v1 与 SSR 验收（2 – 3 周）

### 1.1 单线程 `epoll` 事件循环（RFC-0002 §5）
- [x] 实现 `webr_loop`：单 Session 持有独立 `epoll_fd`、`eventfd` 跨线程安全取消唤醒、最小二叉堆定时器（Min-Heap Timer Wheel）与 4 级内存 Macrotask FIFO 队列
- [x] 实现带 Wall-clock `deadline_ms` 与 `cancel_flag` 检查的 `webr_loop_step()` 及 `webr_session_get_epoll_fd()` / `webr_session_poll_once()`

### 1.2 Linux 传输层与网络安全策略（RFC-0001 §7.1, RFC-0004 §1）
- [x] 定义非阻塞流式传输回调契约（`webr_net_headers_cb` / `webr_net_chunk_cb`，首包即流式回调）
- [x] 实现默认 `minimal` 后端 `transport_curl_multi`：基于 `CURLMOPT_SOCKETFUNCTION` / `CURLMOPT_TIMERFUNCTION` + `curl_multi_socket_action()` 直连 `epoll_fd`（禁用 libcurl 内置 Cookie 与自动重定向）
- [x] 实现协议白名单（仅 `http`/`https`/`about:blank`/受限 `data:`）与响应体流式体积熔断（HTML 10 MB / JS 8 MB / API 16 MB）
- [x] 实现 DNS 解析后 SSRF 校验（拦截环回、私网、Link-Local、`169.254.169.254`、IPv4-mapped IPv6）+ IP 钉扎（`CURLOPT_RESOLVE`）防 DNS Rebinding
- [x] 实现安全重定向状态机（`301`/`302`/`303` vs `307`/`308`，上限 10 跳，跨 Origin 强制剥离 `Authorization`/`Cookie`/`Proxy-Authorization`）
- [x] 接入 `webr_host_hooks_t.policy_check_url` 预检钩子与每 Host 6 并发 / 单 Session 32 并发限流

### 1.3 RFC 6265 Cookie Jar 与 Origin Storage（RFC-0004 §2）
- [x] 实现纯 C11 RFC 6265bis Cookie Jar：Domain/Path 匹配、Host-Only、`Secure`、`HttpOnly`、`SameSite=Lax|Strict|None`、`Expires`/`Max-Age`、`__Secure-`/`__Host-` 前缀校验
- [x] 实现内置 Compact PSL 防超级 Cookie 前缀树与容量淘汰（150/域，4096/全局，4096 B/条）
- [x] 实现按 Origin 分区的 `localStorage`（Session 共享，5 MB/源）与 `sessionStorage`（Page 隔离，5 MB/源）

### 1.4 Canonical Live DOM 与最小样式可见性（RFC-0002 §2, §3.1）
- [x] 封装 Lexbor HTML5 流式解析器（边下载边 `lxb_html_document_parse_chunk()`），集成自动编码探测（BOM / Content-Type / `<meta charset>`，含 GB18030/Shift-JIS/EUC-KR）与节点数上限熔断（100,000）
- [x] 实现 64 位代际句柄 `webr_node_id_t`（`doc_seq` + `gen` + `slot_idx`）与分块 Slab `webr_node_slot_t`（含 `dirty_value`、`flags`、`cached_style`）
- [x] 实现统一 DOM 变异入口 `webr_dom_*()`、`dom_epoch`/`style_epoch` 计数与环形 Mutation Journal（2048 条）
- [x] 实现 Min-Style 7 属性求值器（`display`/`visibility`/`opacity`/`pointer-events`/`content-visibility`/`cursor`/语义隐藏 `[hidden]`/`aria-hidden`/`inert`）
- [x] 实现内联 `style` + `<style>` + 同源 `<link rel="stylesheet">`（上限 8 表、512 KB/表、总规则 16,384 条）分桶倒排规则索引与基于 `style_epoch` 的懒缓存（完全剥离 Lexbor 全量 CSSOM）

### 1.5 APIR v1 语义投影、提取器与 Mode A 交互（RFC-0003 §2, §3, §4）
- [x] 实现 APIR Scratch Arena 扁平数组投影（`webr_agent_node_t`）与零拷贝只读 C 视图 API（`webr_page_snapshot` / `webr_snapshot_get_node` / `webr_snapshot_to_json`）
- [x] 实现语义折叠 DFS：不可见子树剪枝、`visibility:hidden` 子树恢复、保留可交互容器（含 `WEBR_NF_HAS_CLICK_LISTENER` / `cursor:pointer` / `tabindex` / ARIA role）、透明包装器扁平化、文本空白归一化、Token 预算裁剪（`max_nodes` / `max_text_chars` / `mode`）
- [x] 实现简化版 AccName 1.2 计算（`aria-labelledby` → `aria-label` → `<label>`/`alt`/`legend`/`caption` → `placeholder`/`title` → 可见子树文本）
- [x] 实现多源提取器：`ext_form`（隐藏字段脱敏摘要 + 密码掩码）、`ext_structured`（JSON-LD / OpenGraph / Twitter / `rel`）、`ext_feed`（RSS / Atom / Sitemap XML）、`ext_ssr_data`（只读 `__NEXT_DATA__` / `__NUXT_DATA__`）
- [x] 实现统一 Locator（`ref` 代际校验 / 语义 `{role, name, nth, within_ref}` / CSS Selector）与 Actionability 前置校验
- [x] 实现 Mode A Semantic Action：链接导航、表单字段脏状态更新、WHATWG `urlencoded`/`multipart` 序列化与直接 HTTP 提交

### 1.6 M1 出口门禁（RFC-0005 §1.1, §5）
- [x] 构建本地确定性 Class A 测试服务与夹具 `tests/fixtures/test_class_a.c`（GB18030/Shift-JIS SSR + 外链 CSS 隐藏过滤、Cookie + `_csrf` 完整登录与状态导入导出、JSON-LD/OpenGraph/分页点击、RSS/Sitemap、SSRF 与 AIOS `policy_check_url` 阻断）
- [x] **门禁通过（本地 Class A 100% 达标）**：5/5 CTest（39/39 用例）在 Release 与 ASan/UBSan/LSan 下全绿（0 告警 0 泄漏）；GB18030+外链 CSS 导航+APIR 实测 **4.16 ms**（< 15 ms）；`libwebr.so` = **1.614 MiB**（≤ 1.65 MiB M1 门禁）、`webrd` = **1.599 MiB**（≤ 1.75 MiB M1 门禁）
- [ ] 补跑 5 个真实公开互联网 SSR 站点定时冒烟回归（按需手动/CI 外部网络触发）

---

## 阶段 M2：Tier 1 完整闭环 — QuickJS-NG 桥接、事件循环与 React/Vue SPA（4 – 6 周）

### 2.1 QuickJS-NG 宿主初始化与安全熔断（RFC-0001 §4.1, RFC-0002 §4）
- [x] 封装 `webr_js_ctx_t` 懒加载（Tier 0 绝不创建）：`JS_NewRuntime2` 自定义计数分配器、`JS_SetMemoryLimit`（32 MB）、`JS_SetMaxStackSize`（512 KB）、`JS_SetInterruptHandler`（CPU/Wall-clock/取消熔断）
- [x] 实现 `JS_SetHostPromiseRejectionTracker` 收集未捕获异步异常至 `diagnostics.js_errors`
- [x] 注册完整宿主 `JSClassID` 原型继承链与高频 `JSAtom` 预驻留表 `webr_js_atoms_t`
- [x] 实现 QuickJS-NG ↔ Lexbor **双态 GC 所有权模型**：
  - [x] 唯一 Wrapper 缓存（`slot->js_wrapper` 身份一致性）
  - [x] 在树无状态节点弱指针回收（`finalizer` 仅清 `js_wrapper` 不删 Lexbor 节点）
  - [x] 在树有监听器/Expando（含 React `__reactFiber$`/`__reactProps$`）节点通过 `pinned_nodes` + Document `gc_mark` 保活
  - [x] 游离节点子树交由 JS GC + 递归 `gc_mark` 拆环并在 `finalizer` 释放 Lexbor 节点
  - [x] 页面卸载/跨页导航严格先释放 pinned refs 与 `JSRuntime` 再释放 Lexbor Document 与 Arena

### 2.2 HTML5 统一事件循环与脚本加载（RFC-0002 §5）
- [x] 实现完整 Microtask Checkpoint 循环：交替排空 `JS_ExecutePendingJob` 与 `MutationObserver` 复合微任务队列（步数上限 10,000 防死循环）
- [x] 实现 **P0 `MessageChannel` / `MessagePort`**（挂载 P1 内存宏任务队列，支撑 React 18+ Scheduler）
- [x] 实现 `queueMicrotask`、`setTimeout`/`clearTimeout`、`setInterval`/`clearInterval`、虚拟 16 ms `requestAnimationFrame`
- [x] 实现经典 `<script>`（同步阻断 / `async` / `defer` / 内联）与 ESM `<script type="module">`（`JS_SetModuleLoaderFunc` + `<script type="importmap">` + 异步静态依赖图预取）

### 2.3 Web Host API P0 & P1 与虚拟几何桩（RFC-0002 §3.2, §6）
- [x] **全局与环境**：`window`/`self`/`globalThis`、`document`（含 `activeElement`/`defaultView`/`documentElement`/`body`）、`location`、`navigator`、`console`、`performance.now()`（100 µs 精度）、`atob`/`btoa`、`structuredClone`、`crypto.getRandomValues`/`randomUUID`（Linux `getrandom()`）
- [x] **DOM 树与属性**：`Node`/`Element`/`HTMLElement`/`Text`/`Comment`/`DocumentFragment`/`HTMLTemplateElement`（`.content`）全部 P0 增删改查 API + `innerHTML`/`outerHTML` 片段解析 + `classList`/`style`/`createElementNS`
- [x] **选择器**：直连 Lexbor `selectors` 实现 `querySelector`/`querySelectorAll`/`matches`/`closest`/`getElementById`
- [x] **事件系统**：`EventTarget`（`capture`/`once`/`passive`/`signal`）、Capture → Target → Bubble、`composedPath()`、`preventDefault`/`stopPropagation`/`stopImmediatePropagation`、`isTrusted`、内联 `on*` 编译与事件类层级（`UIEvent`/`MouseEvent`/`PointerEvent`/`KeyboardEvent`/`InputEvent`/`FocusEvent`/`CustomEvent`/`MessageEvent`/`HashChangeEvent`/`PopStateEvent`）
- [x] **网络与表单/历史**：异步 `fetch` + `Headers`/`Request`/`Response`/`AbortController`/`AbortSignal` + CORS 校验、`XMLHttpRequest`（复用 `fetch` 传输）、`URL`/`URLSearchParams`、`TextEncoder`/`TextDecoder`、`HTMLInputElement`（原生 `value`/`checked` 描述符）、`HTMLFormElement`、`FormData`、`History`（`pushState`/`replaceState`/`popstate`/`hashchange`）
- [x] **存储与观察器**：`localStorage`/`sessionStorage`、`document.cookie`（屏蔽 `HttpOnly`）、`MutationObserver`、`DOMParser`
- [x] **确定性虚拟几何桩**：虚拟视口（1280×800）、`getBoundingClientRect`/`offsetWidth`/`offsetHeight`/`clientWidth`/`offsetParent`（不可见全 0，可见非零）、`getComputedStyle` 实时对象、`IntersectionObserver` 桩、`ResizeObserver` 桩、`matchMedia`
- [x] 实现未实现 API 缺口遥测探针 `diagnostics.missing_api_hits`

### 2.4 Mode B 交互、Action Settlement、APIR Delta 与三级调度（RFC-0001 §5, RFC-0003 §2.3, §4）
- [x] 实现 Mode B Browser-like Input 完整事件流：`click`（pointer/mouse/focus/click + 默认行为）、`fill`（React `_valueTracker` 重置 + `beforeinput`/`input`/`change` + 可选逐键模式）、`select`、`press` + Transient User Activation（5 秒）
- [x] 实现 Action Settlement：微任务排空 + 飞行中 `fetch`/短定时器追踪 + `settle_quiet_ms`（默认 120 ms）静默收敛
- [x] 实现基于 `source_node` 与 `dom_epoch` 的 **APIR Delta 增量 Diff**（`since_epoch` 未变更短路 / 变更 < 35% 返回 `added`/`updated`/`removed` / 溢出自动回退全量）
- [x] 实现 `WEBR_TIER_AUTO` 自动调度器（SPA 空壳即时晋升 Tier 1 + SSR 页面读取走 Tier 0、动态交互按需热晋升 Tier 1）

### 2.5 M2 出口门禁（RFC-0005 §1.2, §4, §5）
- [x] 搭建 Class B 确定性夹具 `tests/fixtures/test_class_b.c`（SPA 空壳晋升、TodoMVC 动态交互与 APIR Delta、异步 `fetch` + Settlement、虚拟几何/`HttpOnly` 隔离、W3C WebMCP 治理、SSR 热晋升）
- [x] 运行 **1,000 次跨页导航 + JS 求值 + APIR 双轨快照** Soak 压测（ASan/UBSan/LSan 0 错误 / 0 泄漏）
- [x] **门禁状态**：6/6 CTest 在 Release 与 ASan/UBSan/LSan 下全绿；`webrd` = **1.825 MiB**（PASS ≤ 1.90 MiB）；`libwebr.so` = **1.845 MiB**（比 M2 紧门禁 1.80 MiB 略超 45.8 KiB，稳过 M3 门禁 ≤ 2.00 MiB）

---

## 阶段 M3：`webrd` 守护进程、AIOS 治理、WebMCP 与 Tier-2 升级（3 – 4 周）

### 3.1 AIOS 宿主治理钩子与 Identity Relay（RFC-0001 §7.2, RFC-0004 §2.3, §3.2）
- [x] 接入 `webr_host_hooks_t` 核心治理钩子：`policy_check_url`、`confirm_action`、`persist_state`、`on_telemetry`（预留 `transport_override`、`resolve_identity`、`sandbox_enter` ABI 槽位）
- [x] 实现 Identity Relay 作用域凭据注入（`allowed_origins` 白名单、`redact_from_js` 强制 `HttpOnly`、`redact_from_apir`、跨源自动剥离）
- [x] 实现 JSON State Bundle 导出/导入（默认脱敏，支持显式 `include_secrets`）
- [x] 编写最小 C11 **AIOS 集成参考宿主示例** `examples/aios_host_example.c`

### 3.2 W3C WebMCP 与 Tier-2 浏览器升级（RFC-0003 §3.4, §5）
- [x] 在 Tier 1 暴露 `document.modelContext` + `navigator.modelContext` 兼容别名（`registerTool`/`unregisterTool`/`provideContext`/`clearContext`）
- [x] 实现 `webr_page_call_tool()` 及 `annotations` 强制治理（`readOnlyHint`、`untrustedContentHint` 标注、`consequentialHint` 走 `confirm_action` 钩子或默认返回 `WEBR_STATUS_CONFIRMATION_REQ`）
- [x] 实现 Tier-2 升级特征探测（`WEBR_ESC_CHALLENGE` / `WEBR_ESC_CANVAS_UI` / `WEBR_ESC_AUTH_POPUP`，严格不绕过任何反自动化挑战）
- [x] 实现标准 Handoff Bundle 导出（`webr_page_export_handoff`）与完整浏览器认证后的状态回灌

### 3.3 `webrd` 本地 HTTP / WebSocket 守护进程（RFC-0004 §4）
- [x] 实现零依赖 HTTP/1.1 请求解析器与纯 C11 SHA-1 + Base64 RFC 6455 WebSocket 服务端（分片重组、Ping/Pong、Close 握手）
- [x] 实现安全默认监听：Unix Domain Socket（`0600`）或 `127.0.0.1` + 自动 256-bit `WEBRD_TOKEN` + `Host`/`Origin` 防 DNS Rebinding 与 CSWSH 校验
- [x] 实现 `/v1/*` 全套控制面 REST 端点（`health`、`sessions`、`state`、`pages`、`navigate`、`snapshot`、`act`、`tools`、`eval`、`handoff`）
- [x] 实现 `/v1/ws` JSON-RPC 2.0 多方法调度与标准 `-32001..-32008` 错误码映射
- [x] 实现三种隔离模式：`thread`（默认）、`external`（AIOS 托管直通，零特权调用）、`process`（`fork` + `AF_UNIX socketpair` + `PR_SET_NO_NEW_PRIVS` + `RLIMIT_*`，**零 Landlock 硬依赖**）

### 3.4 M3 出口门禁（RFC-0005 §1.3, §4, §5）
- [x] 搭建 Class C 确定性夹具 `tests/fixtures/test_class_c.c`（Identity Relay 跨源隔离、AIOS 钩子全链路、Turnstile 403 / `window.open` 升级探测、Handoff 脱敏与回灌解锁 `/protected`）
- [x] **门禁通过**：7/7 CTest Release 全绿；`webrd` 在线 HTTP REST + 401 鉴权 + JS 求值冒烟测试通过；**`libwebr.so` = 1.860 MiB（≤ 2.00 MiB）**、**`webrd` = 1.892 MiB（≤ 2.10 MiB）**；31 个 `webr_*` 导出符号、0 泄漏、0 C++ 依赖

---

## 阶段 M4：`portable` 静态便携版、深度加固、GBDT Reader 与多语言生态

### 4.1 `portable` 零共享库构建（RFC-0001 §6.1, RFC-0004 §1.1）
- [x] 实现 `src/net/webr_net_portable.c`：纯 POSIX 非阻塞 HTTP/1.1 + 静态裁剪 `Mbed TLS 3.6.8`（TLS 1.2 & TLS 1.3，`cmake/mbedtls_webr_config.h`）+ `miniz 3.0.2`（`gzip`/`deflate` + 炸弹熔断 + `chunked` + 代理 `CONNECT`）
- [x] 验证零 `libcurl`/`libssl`/`libz`/`libstdc++` 外部依赖（`ldd` 仅 `libm.so.6` + `libc.so.6`）、全部 CTest 通过，实测 **`libwebr.so` = 2.02 MiB**、**`webrd` = 2.06 MiB**（远低于 2.65 MiB 警告线与 3.00 MiB 硬红线）

### 4.2 差分测试、模糊测试与 RFC-0006 微型量化 GBDT Reader（RFC-0005 §3-4, RFC-0006）
- [x] 上线差分测试器 `tests/diff/diff_oracle.py`（支持确定性真值与自动探测 Headless Chromium CDP `Accessibility.getFullAXTree`）：实测交互控件召回率 **100.0%**（≥ 95%）、隐藏误报率 **0.00%**（≤ 1%）、表单提交等价性 **100.0%**、SSR 压缩比 **13.0x**
- [x] 接入 5 个 libFuzzer 模糊测试目标（含独立 ASan/UBSan 语料驱动）：`fuzz_html_apir.c`、`fuzz_css_minstyle.c`、`fuzz_cookie_jar.c`、`fuzz_http_ws_daemon.c`、`fuzz_action_json.c`（首轮即检出并修复 `webr_dom.c` 非 UTF-8 解码替换缓冲 `stack-use-after-scope` 真实缺陷）
- [x] 落地 RFC-0006 借鉴 `webxtract` 的纯 C11 零浮点量化 GBDT Reader（`src/semantic/webr_gbdt.c` + `webr_reader.c` + `scripts/train_reader_gbdt.py` + `tests/unit/test_reader.c`），合入 APIR `mode: "reader"`（~17 KiB 代码+权重，200 块文档均值 **1.23 ms**）
- [ ] 按需补齐 P2 流式能力：`ReadableStream`（SSE / 流式响应）、客户端 `WebSocket`（复用 `epoll`）、可选动态链接 `libsqlite3.so.0`（`-DWEBR_ENABLE_SQLITE=ON`）

### 4.3 多语言 FFI 轻量生态与文档
- [x] 发布极薄官方绑定：Python（`bindings/python/webr.py` + 3/3 实测）、Rust（`bindings/rust/webr-sys` 零告警 + 布局断言）、Go（`bindings/go/webr` `go vet` 通过）、Node.js（`bindings/node/webr_addon.c` 纯 C11 N-API 零告警 + 实测）
- [x] 落地端到端 `webrd` HTTP REST + RFC 6455 WebSocket JSON-RPC 2.0 + `external`/`process` 隔离测试 `tests/fixtures/test_webrd.c` 与根 `README.md`
- [ ] 定期运行真实互联网公开站点冒烟回归集并持续扩充 `.webrm` 训练语料
