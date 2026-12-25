# WebR (Agent Web Runtime) 架构设计 RFC 索引

> **状态**：Frozen v1.0-rc1（核心选型已冻结，可进入 M0 实施）  
> **配套实施文档**：[研发路线图 ROADMAP.md](../ROADMAP.md) · [工程实施清单 CHECKLIST.md](../CHECKLIST.md)  
> **项目名称**：**WebR** — 面向 Agent 的微型 Web 执行运行时（Micro Web Runtime for Agents）  
> **实现语言**：纯 C11 / C17（无 C++ 运行时依赖）  
> **目标平台**：Linux 优先（`x86_64` / `aarch64`，面向容器、独立沙箱及 **AIOS** 集成）  
> **交付形态**：`libwebr`（C11 ABI 静态/动态库）+ `webrd`（本地 HTTP / WebSocket 多会话守护进程）  
> **核心体积红线**：`minimal` 配置 stripped **1.2–1.9 MB**（含默认 CJK 编码表）；`portable` 静态便携配置 **≤ 2.8 MB**（绝对红线 **≤ 3.0 MB**）

---

## 1. 已冻结的核心架构决议（Design Freeze Decisions）

| 决策项 | 冻结结论 | 影响范围 |
| :--- | :--- | :--- |
| **项目与符号命名** | 统一命名为 **WebR**；核心库 `libwebr`，头文件 `include/webr/webr.h`，公开符号前缀 `webr_*` / `WEBR_*`，本地守护进程 `webrd`，状态快照 `.webrs` | 全局 |
| **字符编码默认集** | **默认开启 `WEBR_ENABLE_CJK_ENCODINGS=ON`**（内置 UTF-8、UTF-16LE/BE、ISO-8859-1、Windows-1252、GB18030/GBK、Shift-JIS、EUC-KR）；允许显式关闭以做极致裁剪 | RFC-0001 / RFC-0002 |
| **网络构建 Profile 推进策略** | **M0–M3 默认采用 `minimal`**（动态系统 `libcurl.so.4` + `curl_multi_socket_action` 直连 `epoll`，原生 HTTP/2 + TLS 1.3 + `br`/`gzip`）；**M4 补齐 `portable`**（内置精简 HTTP/1.1 + 裁剪 `mbedTLS` + `miniz`） | RFC-0001 / RFC-0004 / RFC-0005 |
| **沙箱与 AIOS 集成策略** | **不硬绑定 Linux Landlock**；改为“引擎内硬熔断 + 可插拔宿主/AIOS 治理接口（`webr_host_hooks_t`）”架构，支持 `external`（AIOS 托管隔离）、`thread`（容器内低延迟默认）、`process`（独立部署 `fork` + `rlimit` + 可选 `seccomp-bpf`）三种模式 | RFC-0001 / RFC-0004 / RFC-0005 |
| **C11 ABI 数据面形态** | **双轨兼容**：面向跨语言 FFI / `webrd` 提供 JSON 缓冲接口（`*_json`），同时面向原生 C / AIOS 进程内嵌提供零拷贝 `webr_snapshot_t` 只读结构视图与迭代器 | RFC-0003 / RFC-0004 |

---

## 2. 文档导航

| 编号 | 文档 | 核心覆盖范围 |
| :--- | :--- | :--- |
| **RFC-0001** | [核心架构、内存模型、AIOS/Linux 隔离与体积预算](./RFC-0001-core-architecture.md) | 架构分层、双产物拓扑、Thread-per-Session 并发模型、四域内存治理、三级执行调度器（Tier 0/1/2）、1–3 MB 体积拆解与编译裁剪、AIOS 协同隔离与安全边界 |
| **RFC-0002** | [双层 DOM、QuickJS-NG 桥接与统一事件循环](./RFC-0002-dom-js-eventloop.md) | Canonical Live DOM（Lexbor）与 64 位代际 `webr_node_id_t` 句柄表、默认 CJK 编码裁剪、零布局最小可见性样式求值、虚拟几何桩、QuickJS-NG 双态 GC 所有权、`epoll` 统一事件循环（含 `MessageChannel`）、Web Host API P0–P3 矩阵 |
| **RFC-0003** | [语义引擎（APIR）、多源提取、双模交互与 Tier-2 升级](./RFC-0003-semantic-apir-action.md) | APIR v1 紧凑 C11 内存模型与 JSON 协议、基于 `dom_epoch` 的增量 Diff、防误折叠可交互容器的语义折叠与简化 AccName、Form/JSON-LD/SSR/RSS/WebMCP 提取器、双模 Action Resolver 与 Tier-2 浏览器 Handoff 协议 |
| **RFC-0004** | [Linux 网络栈、状态与 Identity Relay、C11 ABI 与 `webrd` 协议](./RFC-0004-network-state-protocol.md) | 可插拔传输层（`curl_multi` + `epoll` & `portable`）、RFC 6265 Cookie Jar、分区 Storage 与 Identity Relay、完整 `webr.h` C11 ABI（含 `webr_host_hooks_t` AIOS 钩子与零拷贝 `webr_snapshot_t`）、`webrd` 本地 REST + WebSocket JSON-RPC 2.0 协议 |
| **RFC-0005** | [验收基准、体积门禁、差分测试与演进路线图](./RFC-0005-verification-roadmap.md) | SSR / React & Vue SPA / 登录态动态站点三类验收指标、`bloaty` 自动体积门禁、Chromium Headless 差分测试器（Differential Oracle）、ASan/UBSan/libFuzzer 内存安全体系与 M0–M4 里程碑 |
| **RFC-0006** | [微型量化 GBDT 正文提取与显著性裁剪引擎](./RFC-0006-reader-gbdt-salience.md) | 借鉴 `webxtract` 的纯 C11 零浮点量化 GBDT 森林（`WBRM` v1 / `.webrm`）、24 维中英双语窗口感知块特征、Title/Author/Date/PageType 排序器与 APIR `mode: "reader"` 深度融合 |

---

## 3. 模块与协议依赖全景

```mermaid
flowchart TB
    subgraph Clients["外部调用方与宿主生态"]
        AIOS["AIOS Kernel / Agent OS (进程内嵌或外部隔离托管)"]
        FFI["Rust / Python / Go / Node FFI"]
        Agent["Agent / Orchestrator (HTTP/WS)"]
    end

    subgraph Interface["接口与控制面 (RFC-0004)"]
        ABI["libwebr C11 ABI (webr.h + webr_host_hooks_t)"]
        Daemon["webrd 本地守护进程 (REST + WS JSON-RPC)"]
    end

    subgraph Core["WebR 核心运行时 (RFC-0001 ~ 0004)"]
        Sched["Execution Tier Scheduler (Tier 0 / 1 / 2)"]
        Sem["Semantic Engine (APIR v1 / Extractors / WebMCP)"]
        Act["Action Resolver (Semantic + Browser-like Input)"]
        DOM["Dual-Layer DOM (Lexbor + Handle Table + Min-Style)"]
        JS["JS Host Runtime (QuickJS-NG + epoll Event Loop)"]
        Net["Network & State (HTTP/TLS + Cookie Jar + Identity Relay)"]
    end

    subgraph Escalation["外部兜底 (RFC-0003)"]
        CDP["Tier 2: Headless Chromium / CDP Adapter"]
    end

    AIOS --> ABI
    FFI --> ABI
    Agent --> Daemon
    Daemon --> ABI
    ABI --> Sched
    Sched --> Sem
    Sched --> Act
    Sched --> Net
    Act --> DOM
    Act --> JS
    Sem --> DOM
    JS <--> DOM
    JS --> Net
    DOM --> Net
    Sched -. "Handoff Bundle" .-> CDP
```

---

## 4. WebR 的八条架构铁律

1. **协议执行优先于像素渲染**：核心管线为 `Network → Live DOM → Semantic Model (APIR) → State → Action`，彻底放弃 CSS Box Layout、Flexbox/Grid、字体 Shaping、Paint 与 GPU Compositor。
2. **双层 DOM 不可合并**：Live DOM 必须忠实保留 WHATWG 树结构（包括注释锚点与文本边界）以兼容 React/Vue Hydration；Agent 看到的折叠语义树（APIR）必须是按需计算的只读投影。
3. **无布局不等于零样式**：保留 7 属性极小样式子集（`display`/`visibility`/`opacity`/`pointer-events`/`content-visibility`/`cursor`/语义隐藏）与确定性虚拟几何桩，防止暴露隐藏元素或导致 SPA 布局探测卡死。
4. **JavaScript 懒加载（Lazy Boot）**：Tier 0 纯 HTML/表单/结构化数据/静态链接绝不初始化 `JSRuntime`；仅当页面需要脚本执行或动态交互时按需启动 QuickJS-NG。
5. **单线程确定性核心**：单个 Session（含 `JSRuntime`、Live DOM 与 `epoll` 事件循环）严格运行在同一 OS 线程，零锁竞争、确定性重放、易于由 AIOS 或守护进程统一调度隔离。
6. **体积是一等架构约束**：纯 C11/C17 零 C++ 运行时，不静态链接 OpenSSL；所有依赖经过模块裁剪与 CI 体积门禁校验。
7. **OS 沙箱解耦与合规边界显式化**：引擎内强制执行内存/CPU/SSRF/脱敏熔断，OS 级隔离与权限仲裁通过统一钩子交由 **AIOS** 或部署环境管理（不硬耦合 Landlock）；绝不内置 CAPTCHA 破解、指纹伪装或访问控制绕过，遇受限场景按标准 Tier-2 协议升级完整浏览器。
8. **单一 C11 真相源**：核心引擎以 `libwebr` 实现，`webrd` 守护进程仅作薄协议控制面封装 `libwebr`，保证嵌入模式、AIOS 集成模式与服务模式语义 100% 一致。

---

## 5. 核心术语表

| 术语 | 定义 |
| :--- | :--- |
| **WebR** | Agent Web Runtime，专为 AI Agent 设计的 1–3 MB 级微型 Web 执行引擎。 |
| **Canonical Live DOM** | 由 Lexbor 维护的完整 WHATWG DOM 树，直接对接 JS DOM API 与 CSS 选择器匹配。 |
| **APIR** | Agent Page Intermediate Representation，面向 Agent 的紧凑语义快照与增量变更协议。 |
| **`webr_node_id_t`** | 64 位带代际校验的稳定节点句柄（`doc_seq` + `gen` + `slot_idx`），安全映射 Live DOM 与 APIR `ref`。 |
| **Tier 0 / Tier 1 / Tier 2** | 三级执行层级：Tier 0（零 JS 解析与直接协议执行）、Tier 1（QuickJS-NG 微执行环境）、Tier 2（外部完整浏览器升级）。 |
| **Action Settlement** | 交互动作执行后的状态收敛窗口（排空微任务、观察短窗 DOM 变更与飞行中 `fetch`）。 |
| **Identity Relay** | 受控会话凭据注入与隔离机制，允许宿主或 AIOS 向白名单域名中继登录态而不向 LLM 暴露原始机密。 |
| **`webr_host_hooks_t`** | 面向 AIOS 与高级宿主的可插拔治理钩子表（出口网络仲裁、凭据中继、存储后端、高风险操作确认、可观测性审计）。 |
| **WebMCP** | W3C Web Machine Learning CG 提案的浏览器端工具协议（`document.modelContext` / `navigator.modelContext`）。 |
