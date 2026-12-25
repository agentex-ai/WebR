# WebR 研发路线图（Roadmap v1.0）

> **项目**：WebR（Micro Web Runtime for Agents）  
> **技术基线**：纯 C11/C17 · Linux 优先 · Lexbor（默认含 CJK 编码）+ QuickJS-NG + yyjson · `libwebr` + `webrd` · 原生 AIOS 钩子集成  
> **配套清单**：逐项可勾选执行条目见 [CHECKLIST.md](./CHECKLIST.md)；完整架构规范见 [RFC 索引](./rfc/README.md)

---

## 1. 里程碑依赖总览（M0 → M4）

```mermaid
flowchart LR
    M0["M0: 构建基线与体积实测\n(1–2 周)\nCMake + 裁剪链接 + webr.h + bloaty"]
    M1["M1: Tier 0 完整闭环\n(2–3 周)\nepoll + curl_multi + Cookie + APIR v1 + SSR"]
    M2["M2: Tier 1 SPA 引擎\n(4–6 周)\nQuickJS-NG + 双层DOM + Host API + React/Vue"]
    M3["M3: webrd + AIOS + WebMCP\n(3–4 周)\nREST/WS + Host Hooks + Identity Relay + Tier-2"]
    M4["M4: portable + 加固 + FFI\n(持续演进)\nmbedTLS 静态便携 + Fuzzing + 多语言绑定"]

    M0 --> M1
    M1 --> M2
    M2 --> M3
    M3 --> M4
```

---

## 2. 阶段目标与关键指标演进表

| 阶段 | 核心能力目标 | 验收站点覆盖 | 体积门禁（Linux x86_64 Stripped, CJK ON） | 性能与稳定性目标 |
| :--- | :--- | :--- | :--- | :--- |
| **M0** | CMake + Ninja 骨架、`webr.h` v1.0 冻结、Lexbor（Core+CJK）/ QuickJS-NG / yyjson 裁剪集成、`webr_base` 内存域 | 空壳冒烟 + 符号导出检查 | 第三方静态基线 **≤ 1.35 MB** | CI 自动产出 `bloaty` + `size -A` + `ldd` 报告 |
| **M1** | 单线程 `epoll` 循环、`curl_multi` + SSRF 钉扎、RFC 6265 Cookie Jar、Lexbor 流式 DOM + Min-Style 7 属性、APIR v1 双轨（零拷贝 + JSON）、Mode A Semantic Action | **Class A（SSR / 表单 / CJK / JSON-LD / RSS）100% 通过** | `libwebr.so` **≤ 1.65 MB** | Tier 0 冷启动 **< 2 ms**；单页解析+APIR **< 15 ms**；RSS **< 8 MB**；Token 压缩 **≥ 15x** |
| **M2** | QuickJS-NG ↔ Lexbor 双态 GC 桥接、`MessageChannel` + `MutationObserver` 复合微任务、虚拟几何桩、Web Host API P0/P1、ESM 加载器、Mode B Browser-like Input、APIR Delta、Tier 0→1 自动调度 | **Class B（React 18 / Vue 3 TodoMVC + Next.js SSR+Hydration 电商全链路）100% 通过** | `libwebr.so` **≤ 1.80 MB**（硬红线 2.00 MB） | Tier 1 冷启动 **< 10 ms**；SPA Hydration **< 150 ms**；RSS **< 32 MB**；1,000 次导航压测 0 泄漏 |
| **M3** | `webrd` 本地 HTTP REST + RFC 6455 WS JSON-RPC 2.0、`external`/`thread`/`process` 三隔离模式、完整 AIOS `webr_host_hooks_t`、Identity Relay + `.webrs`、W3C WebMCP、Tier-2 浏览器 Handoff | **Class C（登录态 + CSRF + JWT + AIOS 治理 + WebMCP + Tier-2 升级）100% 通过** | `webrd` (`minimal`) **≤ 1.90 MB**（硬红线 2.10 MB） | Worker 崩溃隔离 0 波及其他会话；高风险 WebMCP 100% 触发仲裁；SSRF 100% 拦截 |
| **M4** | `portable` 静态后端（HTTP/1.1 + 裁剪 `mbedTLS` + `miniz`）、Chromium 差分测试面板、5 目标 libFuzzer、Python/Rust/Go/Node 官方轻绑定、P2 流式能力（WebSocket 客户端 / SSE） | 真实互联网公开站点持续回归 + Chromium 差分对标 | `webrd` (`portable`) **≤ 2.90 MB**（绝对红线 **3.00 MB**） | Chromium 交互控件召回率 **≥ 95%**；隐藏节点误报 **≤ 1%**；Fuzzer 持续 0 Crash |

---

## 3. 并行工作流与模块交付矩阵

为缩短关键路径，自 M1 起可按 4 条解耦工作流并行推进：

```mermaid
flowchart TD
    subgraph WS1["流 1：内核与基础运行时"]
        A0["M0: webr_base + 构建裁剪"] --> A1["M1: webr_loop + webr_net + Cookie/Storage"]
        A1 --> A2["M2: webr_js (QuickJS-NG + GC 桥接 + Event Loop)"]
        A2 --> A4["M4: portable HTTP/1.1 + mbedTLS"]
    end

    subgraph WS2["流 2：DOM、语义与交互"]
        B1["M1: webr_dom + Min-Style + APIR v1 + Extractors + Mode A"] --> B2["M2: 虚拟几何桩 + Web Host DOM/Events + Mode B + APIR Delta"]
        B2 --> B3["M3: WebMCP + Tier-2 Escalation & Handoff"]
    end

    subgraph WS3["流 3：控制面与 AIOS 生态"]
        C0["M0: webr.h C11 ABI 冻结"] --> C3["M3: webr_host_hooks_t (AIOS) + Identity Relay + webrd REST/WS"]
        C3 --> C4["M4: Python/Rust/Go/Node FFI 绑定"]
    end

    subgraph WS4["流 4：质量、体积与安全门禁"]
        D0["M0: bloaty/ldd 体积 CI + ASan/UBSan"] --> D1["M1: Class A SSR/CJK 夹具"]
        D1 --> D2["M2: Class B React/Vue 夹具 + 千次泄漏压测"]
        D2 --> D3["M3: Class C 登录/AIOS/安全红队单测"]
        D3 --> D4["M4: Chromium 差分测试 + 5 目标 libFuzzer"]
    end
```

---

## 4. 关键架构决策检查点（Stage Gates）

每个里程碑结束前必须通过以下 **Go / No-Go 门禁**，未达标不得进入下一阶段：

1. **Gate 0（M0 出口 — 体积真相验证）**：在真实 Linux x86_64 环境下实测 `QuickJS-NG + 裁剪 Lexbor（含 CJK）+ yyjson` 的 stripped ELF 基线体积。若 > 1.35 MB，立即在 M0 阶段调整 Lexbor 编译单元与 `.rodata` 查表，绝不带着体积债进入 M1。
2. **Gate 1（M1 出口 — 零 JS 协议闭环）**：在完全不初始化 QuickJS-NG 的情况下，稳定跑通 SSR 文档（含中文 GB18030 / 日文 Shift-JIS）、原生 HTML 表单提交、Cookie 维持、JSON-LD/RSS 提取与双轨 APIR 快照，且 ASan/LSan 零告警。
3. **Gate 2（M2 出口 — SPA 生命线验证）**：完整跑通 React 18 TodoMVC、Vue 3 TodoMVC 与本地 Next.js SSR+Hydration 电商全链路，确认双层 DOM 无 Hydration Mismatch、QuickJS↔DOM 双态 GC 历经 1,000 次跨页导航零内存泄漏、`libwebr.so` 仍 ≤ 1.80 MB。
4. **Gate 3（M3 出口 — 生产可用性与 AIOS 就绪）**：`webrd` 同时验证 `thread`、`external`（AIOS 模拟宿主钩子）与 `process`（强隔离容错）三种模式；WebMCP 安全确认、Identity Relay 零凭据泄漏、Tier-2 Handoff 双向回灌全部通过。
5. **Gate 4（M4 出口 — 便携发布与长稳加固）**：`portable` 单文件 ≤ 2.90 MB 在 `FROM scratch` 容器运行通过；Chromium 差分测试达标；libFuzzer 连续跑测无内存安全漏洞。
