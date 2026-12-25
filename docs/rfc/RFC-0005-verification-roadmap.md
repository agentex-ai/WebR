# RFC-0005：验收基准、体积门禁、差分测试与分阶段研发路线图

- **RFC 编号**：0005
- **标题**：Verification Benchmarks, Binary Size CI Gates, Chromium Differential Oracle, C11 Safety & Phased Roadmap
- **状态**：Frozen v1.0-rc1
- **关联文档**：[RFC-0001](./RFC-0001-core-architecture.md) · [RFC-0002](./RFC-0002-dom-js-eventloop.md) · [RFC-0003](./RFC-0003-semantic-apir-action.md) · [RFC-0004](./RFC-0004-network-state-protocol.md)

---

## 1. 三类目标站点验收基准（Acceptance Benchmark Suite）

WebR 建立**本地确定性夹具（Deterministic Local Fixtures，零网络抖动，CI 必跑）**与**真实互联网公开站点冒烟集（Live Smoke Suite，定时回归）**双轨验收体系。

### 1.1 Class A：普通服务端渲染 / 静态与结构化站点（M1 验收核心）

| 测试场景 | 本地夹具 / 代表样例 | 核心验收指标 |
| :--- | :--- | :--- |
| **多语言文档与百科类** | Wikipedia 风格中/英/日文章（含 GB18030 / Shift-JIS 编码回归页、目录、表格、隐藏折叠栏） | Tier 0 零 JS 完成；CJK 编码 0 乱码；解析 + APIR 投影 P95 **< 15 ms**；相对原始 HTML Token 压缩比 **≥ 15x**；`display:none` 节点 0 泄漏 |
| **列表与分页导航** | Hacker News / 论坛列表 + `rel="next"` 分页 + 站内搜索框 | 链接与表单提取准确率 **100%**；Semantic Action 提交搜索并完成导航 |
| **复杂 HTML 表单与结构化源** | 多字段表单（`<select>`、checkbox、radio、hidden `_csrf`）、JSON-LD Product 页、RSS/Atom/Sitemap XML | 表单序列化载荷与 Chromium 字节级一致；JSON-LD / Feed 提取 0 错误；单页 RSS **< 8 MB** |

### 1.2 Class B：现代 React / Vue / Next.js / Nuxt SPA（M2 验收核心）

| 测试场景 | 本地夹具 / 代表样例 | 核心验收指标 |
| :--- | :--- | :--- |
| **纯客户端 CSR SPA** | React 18 TodoMVC（`createRoot` + 受控 `input` + 筛选/删除）、Vue 3 Composition API TodoMVC（`<template>` + Comment 锚点 + `v-model`） | 自动识别空壳晋升 Tier 1；增删改查全流程 **100%** 通过；无未捕获 JS 异常 |
| **SSR + Hydration 电商全链路** | 本地可控 Next.js App（SSR 首屏列表 → 筛选商品 → 详情页选规格 → 加入购物车 → 异步 `fetch` 刷新角标 → 结算页提交） | 首屏读取走 Tier 0；交互热晋升 Tier 1 且 **零 Hydration Mismatch**；冷启动+Hydration P95 **< 150 ms**；RSS **< 32 MB** |
| **动态虚拟列表与弹层** | Radix / Headless UI 模态框 + `IntersectionObserver` 懒加载分页 + History `pushState` 路由切换 | 虚拟几何桩触发懒加载；打开模态框后 APIR Delta 精准增量返回 `<dialog>` 并隐藏背景 `inert` 内容 |

### 1.3 Class C：登录态动态站点、AIOS 治理、WebMCP 与 Tier-2 升级（M3 验收核心）

| 测试场景 | 本地夹具 / 代表样例 | 核心验收指标 |
| :--- | :--- | :--- |
| **Cookie/Session + CSRF 登录** | 本地多步登录服务（GET CSRF → POST 登录 → 302 写 `HttpOnly; Secure; SameSite=Lax` Cookie → 受保护仪表盘） | `HttpOnly` Cookie 网络自动携带且 `document.cookie` 不可见；`.webrs` 状态导入后免密复现 |
| **JWT + Identity Relay + AIOS Hooks** | `Authorization: Bearer` + `localStorage` 会话 + 模拟 AIOS `policy_check_url` / `resolve_identity` 钩子 + 开放重定向陷阱 | 白名单外 Origin 100% 剥离敏感头；AIOS 策略拒绝立即返回 `WEBR_ERR_POLICY_DENIED`；APIR/日志 0 凭据泄漏 |
| **WebMCP 原生工具站点** | 注册只读工具（`readOnlyHint: true`）与高风险支付工具（`consequentialHint: true`）的 SPA | `tools[]` 自动发现；支付工具触发 AIOS `confirm_action` 钩子（未注册时默认返回 `WEBR_STATUS_CONFIRMATION_REQ`） |
| **Tier-2 浏览器升级验证** | 模拟 Turnstile/CAPTCHA 挑战页、全屏 `<canvas>` 编辑器、第三方 OAuth `window.open` 弹窗 | 绝不绕过或卡死；500 ms 内返回准确 `WEBR_ESC_*` 与 Handoff Bundle；导入模拟真实浏览器登录态后无缝恢复 |

---

## 2. 自动化二进制体积 CI 门禁

体积是 WebR 的一等约束，从 **M0 第一个提交**起接入 CI 门禁（以下门禁均基于默认 **`WEBR_ENABLE_CJK_ENCODINGS=ON`**）。

### 2.1 硬性体积门禁表（Linux x86_64 Release Stripped）

| 构建产物 / Profile | 警告阈值（CI 标黄） | 硬失败门禁（阻止合并） | 依赖检查要求（`ldd`） |
| :--- | :--- | :--- | :--- |
| `libwebr.so` (`minimal`, 默认 CJK ON) | 1.70 MB | **2.00 MB** | 仅允许 `libc`, `libm`, `libpthread`, `libcurl`, `libz`；**严禁** `libstdc++` 意外引入 |
| `libwebr.so` (`minimal`, CJK OFF 参考构建) | 1.50 MB | **1.80 MB** | 同上 |
| `webrd` (`minimal`, 默认 CJK ON) | 1.80 MB | **2.10 MB** | 同上，且 `nm -D` 确认无冗余符号膨胀 |
| `webrd` (`portable` 静态 TLS + CJK ON) | 2.65 MB | **2.90 MB**（绝对红线 3.00 MB） | 仅允许 `libc`, `libm`（或 musl 全静态） |

### 2.2 每次 PR 必跑的体积剖析流水线

1. 使用 `size -A` 记录 `.text`、`.rodata`、`.data` 分节字节数并与 `main` 基线做 Delta Diff（单 PR 增幅 > 32 KB 需说明原因）；
2. 运行 `bloaty --domain=file -d compileunits,symbols` 输出 Top-20 体积贡献源，第一时间捕获意外引入的编码表或死代码；
3. 检查 `libwebr.so` 导出符号表（`nm -D --defined-only`）：确认 100% 导出符号均以 `webr_` 开头，零 Lexbor / QuickJS-NG / yyjson 符号泄漏。

---

## 3. Chromium Headless 差分测试器（Differential Oracle）

```mermaid
flowchart LR
    Fix["同一组本地 Fixture 页面与任务脚本"] --> WEBR["WebR (libwebr / webrd)"]
    Fix --> CHR["Headless Chromium (CDP Accessibility + Network)"]
    WEBR --> CMP["Differential Comparator"]
    CHR --> CMP
    CMP --> RPT["保真度报告：角色覆盖率 / AccName 一致率 / 表单载荷等价性 / Token 压缩比 / 延迟与 RSS 对比"]
```

- **核心可交互控件召回率（Interactive Recall）**：对比 Chromium CDP `Accessibility.getFullAXTree` 中的可见交互控件，目标 **≥ 95%**；
- **隐藏节点误报率（Hidden False Positive Rate）**：目标 **≤ 1%**；
- **表单与 API 副作用等价性**：在本地测试服务端比对最终状态与请求载荷，目标 **100%** 一致。

---

## 4. 纯 C11 内存安全、模糊测试与安全红队验证

1. **Sanitizer 全量门禁（每次 PR）**：Debug/CI 构建全量通过 `-fsanitize=address,undefined`（ASan + UBSan）与 LeakSanitizer（LSan），0 报错、0 泄漏；
2. **千次导航稳定性压测（Soak & Leak Test）**：单 `webr_session_t` 循环执行 **1,000 次**跨站导航 + Tier 1 React SPA Hydration + 交互 + APIR 快照（同时覆盖零拷贝 `webr_snapshot_t` 与 `*_json` 双轨），要求 RSS 稳定无单调增长；
3. **持续模糊测试（libFuzzer 5 大目标）**：`fuzz_html_apir`、`fuzz_css_minstyle`、`fuzz_cookie_jar`、`fuzz_http_ws_daemon`、`fuzz_action_json`；
4. **安全红队与 AIOS 钩子单测**：
   - SSRF 测试：`127.0.0.1`、`[::1]`、`0.0.0.0`、`169.254.169.254`、302 跳内网 IP、DNS 重绑定 100% 阻断；
   - AIOS 治理测试：验证 `policy_check_url`、`resolve_identity`、`confirm_action`、`sandbox_enter` 与 `on_telemetry` 钩子全链路生效且异常输入不崩溃；
   - 独立进程容错测试：验证 `WEBRD_ISOLATION=process` 下 Worker 触发 OOM / 死循环 / 主动 `abort()` 时，Master 毫秒级回收且其他并发 Session 0 受影响。

---

## 5. 分阶段研发路线图（M0 → M4）

### M0：构建基线、头文件冻结与体积实测（1 – 2 周）
- **核心交付**：
  - 建立 CMake + Ninja 构建骨架，集成 Lexbor（`LEXBOR_BUILD_SEPARATELY=ON`，默认 `WEBR_ENABLE_CJK_ENCODINGS=ON`）、QuickJS-NG（无 `quickjs-libc`）与 `yyjson`；
  - 冻结 `include/webr/webr.h` v1.0 公共头文件（含 `webr_host_hooks_t` 与零拷贝 `webr_snapshot_t`）及 `webr.map` 符号导出表；
  - 实现 `webr_base`（Arena/Slab/Budget/Error）与最小可链接 `libwebr.so` + `webrd`；
- **硬出口门禁**：Linux x86_64 实测 `bloaty` 报告，确认 **QuickJS-NG + 裁剪 Lexbor（含 CJK）+ yyjson 静态基线 ≤ 1.35 MB**，立即校准任何超出预期的 `.rodata` 表。

### M1：Tier 0 完整闭环 — 网络、状态、APIR v1 与 SSR 站点验收（2 – 3 周）
- **核心交付**：
  - `webr_loop`（Linux `epoll` 单线程循环）+ `webr_net`（`curl_multi_socket_action` + SSRF 钉扎 + 重定向 + AIOS 策略钩子）；
  - RFC 6265 Cookie Jar + Origin Storage；
  - `webr_dom`（Lexbor 流式解析 + 代际句柄表 + Min-Style 7 属性可见性求值）；
  - `webr_semantic`（APIR v1 双轨投影、语义折叠、AccName、Form/JSON-LD/RSS/SSR 提取器）与 Mode A Semantic Action；
- **硬出口门禁**：Class A 全部本地夹具（含 GB18030/Shift-JIS 页）+ 5 个真实公开 SSR 站点全绿；单页解析+APIR < 15 ms；ASan/LSan 0 告警。

### M2：Tier 1 完整闭环 — QuickJS-NG 桥接、事件循环与 React/Vue SPA 验收（4 – 6 周）
- **核心交付**：
  - QuickJS-NG ↔ Lexbor 双态 GC 所有权桥接与 Atom 预驻留表；
  - `MessageChannel`、`MutationObserver` 复合微任务循环、虚拟几何桩（`getBoundingClientRect`/`IntersectionObserver`/`ResizeObserver`/`matchMedia`）；
  - Web Host API P0/P1 全量实现（`fetch`+`AbortController`+CORS、`History`、`localStorage`/`document.cookie`、ESM `<script type="module">` 预取加载器）；
  - Mode B Browser-like Input 完整事件序列（含 React Native Value Setter 与根委托冒泡）、Action Settlement、APIR Delta 与 Tier 0→1 自动调度器；
- **硬出口门禁**：React 18 TodoMVC、Vue 3 TodoMVC、本地 Next.js SSR+Hydration 电商全链路夹具 **100%** 通过；千次导航压测 RSS 稳定无泄漏；`libwebr.so` ≤ 1.80 MB。

### M3：`webrd` 守护进程、AIOS 集成钩子、Identity Relay、WebMCP 与 Tier-2 升级（3 – 4 周）
- **核心交付**：
  - `webrd` 自研 HTTP/1.1 REST + RFC 6455 WebSocket JSON-RPC 2.0 守护进程；
  - `thread` / `external`（AIOS 托管）/ `process`（`fork` + `rlimit` + 可选 `seccomp-bpf`）三种隔离模式；
  - 完整 `webr_host_hooks_t` AIOS 集成参考示例、Identity Relay 与 `.webrs` 状态持久化；
  - W3C WebMCP 适配器（`document.modelContext` + `confirm_action` 仲裁）与 Tier-2 Handoff 双向回灌（附参考 CDP Adapter 示例）；
- **硬出口门禁**：Class C 全部验收夹具通过；`webrd` stripped ≤ 1.90 MB（`minimal`）。

### M4：`portable` 静态构建、安全加固与多语言 FFI 生态（持续演进）
- **核心交付**：
  - `transport_native_tls`（内置 HTTP/1.1 + 裁剪 `mbedTLS` + `miniz`），打通 `FROM scratch` 单文件 ≤ 2.90 MB（硬红线 3.00 MB）发布；
  - 接入 5 个 libFuzzer 持续模糊测试目标与 Chromium 差分测试面板；
  - 提供极薄官方 FFI 封装（Python `cffi`、Rust `sys` crate、Go `cgo`、Node N-API）及按需扩展（客户端 WebSocket、`ReadableStream` SSE、可选动态 SQLite）。

---

## 6. 核心工程风险与前置缓解矩阵

| 风险 | 严重度 | 根因 | 前置缓解方案（已固化入 RFC） |
| :--- | :---: | :--- | :--- |
| **Lexbor 编码表或 QuickJS 导致体积逼近红线** | 高 | 含 CJK 编码表后 `.rodata` 基线抬高 ~140 KB，若误引入全量编码表或 `quickjs-libc` 会直接超 2 MB | M0 首周实测 `bloaty`；Lexbor 精确裁剪至 Core + 仅 GB18030/Shift-JIS/EUC-KR；强制 `-Os -flto -Wl,--gc-sections` 与 CI 门禁 |
| **React / Vue 真实站点 Hydration 崩溃或事件失效** | 高 | 过早折叠 DOM、GC 回收带 `__reactFiber$` 的 Wrapper、缺 `MessageChannel` 或未用原生 `value` setter | RFC-0002 强制双层 DOM + `gc_mark` 保活带状态在树节点 + P0 `MessageChannel` + Mode B 完整事件流与原生 setter |
| **无布局导致隐藏菜单泄漏或懒加载停滞** | 中高 | 不求值 `display:none` 或几何查询恒返回 0 | RFC-0002 7 属性最小样式求值 + 确定性虚拟几何桩 + `IntersectionObserver` 桩 |
| **与 AIOS 沙箱嵌套冲突** | 中 | 在已有外层隔离环境下强行调用 Landlock / 命名空间系统调用会导致权限报错或策略割裂 | 彻底解耦 Landlock；提供 `external` / `thread` / `process` 三模式与 `webr_host_hooks_t` 一等治理接口 |
| **C11 内存安全缺陷（UAF / 越界 / 泄漏）** | 高 | 复杂 DOM 树与 JS GC 交互易引入悬空指针 | 64 位代际句柄 `webr_node_id_t` + 四域 Arena + PR 级 ASan/UBSan/LSan + 5 目标 libFuzzer |
| **长尾反自动化挑战或重型 Web API 失控** | 中 | 试图在 2 MB 内追赶完整 Chromium 会破坏架构边界 | 严守边界：不做 Canvas/WebGL/指纹伪装，用标准 Tier-2 Handoff 协议与完整浏览器协同分工 |
