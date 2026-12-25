# RFC-0004：Linux 优先网络栈、状态与 Identity Relay、C11 ABI 与 `webrd` 守护进程协议

- **RFC 编号**：0004
- **标题**：Linux-First Network Transport, Cookie/Storage & Identity Relay, C11 Public ABI (`webr.h`), AIOS Host Hooks & `webrd` Local Daemon Protocol
- **状态**：Frozen v1.0-rc1
- **关联文档**：[RFC-0001](./RFC-0001-core-architecture.md) · [RFC-0002](./RFC-0002-dom-js-eventloop.md) · [RFC-0003](./RFC-0003-semantic-apir-action.md)

---

## 1. Linux 优先网络与 TLS 传输栈（`webr_net`）

### 1.1 可插拔传输抽象与冻结演进路线（`webr_transport_vtable_t`）

WebR 将底层非阻塞网络 I/O 抽象为统一传输接口（支持分片流式回调，边下载 HTML 边喂给 Lexbor `lxb_html_document_parse_chunk()`），按已冻结路线分两阶段支持内置后端，并额外允许 **AIOS** 通过 `webr_host_hooks_t.transport_override` 完全接管网络出口：

| 特性 | 后端 A：`transport_curl_multi`（**M0–M3 默认 `minimal`**） | 后端 B：`transport_native_tls`（**M4 `portable` 静态便携**） | 后端 C：**AIOS / Host Transport Override** |
| :--- | :--- | :--- | :--- |
| **实现方式** | 动态链接系统 `libcurl.so.4`，通过 **`curl_multi_socket_action()`** 挂载至 WebR 自身的单线程 `epoll_fd` | 内置精简 HTTP/1.1 状态机（~25 KB）+ 静态裁剪版 `mbedTLS`（~280 KB）+ `miniz`（~35 KB） | 由 AIOS / 宿主注册的异步回调表直接代发请求并推送响应流 |
| **核心体积增量** | **~15–25 KB**（仅胶水适配器） | **~340–450 KB**（单文件零外部共享库） | **~2 KB**（钩子分发） |
| **协议覆盖** | HTTP/1.1 + **HTTP/2**（ALPN 多路复用）、TLS 1.3、系统 CA、`gzip`/`deflate`/`br`、代理、连接池 | HTTP/1.1、TLS 1.2/1.3、Keep-Alive、`gzip`/`deflate`、HTTP 代理 | 继承 AIOS 统一网络网关、审计与零信任出口策略 |
| **适用环境** | Debian / Ubuntu / Alpine 等常规 Linux 容器与开发机 | `FROM scratch` / Distroless 无系统库沙箱 | AIOS 托管无外网直连沙箱 |

**统一控制纪律**：在 `transport_curl_multi` 中显式禁用 libcurl 内置 Cookie 引擎与自动重定向（`CURLOPT_FOLLOWLOCATION = 0L`, `CURLOPT_COOKIEFILE = NULL`），**全部 Cookie 策略、跨源重定向脱敏、SSRF DNS 钉扎与 CORS 校验均由 `webr_net` 统一接管**，保证三种后端行为 100% 一致。

### 1.2 统一网络策略层（跨后端共享）

1. **SSRF 防护、AIOS 策略仲裁与 DNS 钉扎**：
   - 发起请求前若注册了 `webr_host_hooks_t.policy_check_url`，先交由 AIOS 策略引擎仲裁；
   - 通过内置或宿主解析拿到 IP 列表，按 RFC-0001 §7.1 校验（默认拒绝环回、私网、Link-Local、`169.254.169.254` 等），并将校验通过的 IP 钉扎到该次连接（`CURLOPT_RESOLVE` 或直连校验后的 `sockaddr`），彻底杜绝 TOCTOU DNS Rebinding。
2. **安全重定向状态机**：
   - 严格区分 `301`/`302`/`303`（POST→GET 转换）与 `307`/`308`（保持原方法与请求体），默认上限 10 跳；
   - **跨源敏感头剥离（Mandatory）**：跨 Origin 重定向时强制剥离 `Authorization`、`Cookie`、`Proxy-Authorization`。
3. **CORS 与 `fetch` 边界**：遵循 WHATWG Fetch 规范处理 `same-origin`/`cors`/`no-cors`、`OPTIONS` 预检及 `Access-Control-Allow-*` 响应校验，防止不可信页面脚本跨站窃取用户其他域数据。
4. **并发与体积限流**：默认每 Host 最大 6 条并发连接、单 Session 最大 32 条飞行中请求；响应体流式硬上限（HTML ≤ 10 MB，脚本 ≤ 8 MB，API JSON ≤ 16 MB）。

---

## 2. RFC 6265 Cookie Jar、分区存储与 Identity Relay

### 2.1 纯 C11 RFC 6265 Cookie Jar

在 `webr_net` 中自研紧凑 RFC 6265bis Cookie Jar（~20 KB 代码）：
- 完整支持 `Domain` / `Path` / `Expires` / `Max-Age` / `Secure` / `HttpOnly` / `SameSite=Lax|Strict|None`（缺省按 `Lax` 处理）与 `__Secure-` / `__Host-` 前缀强制校验；
- 内置紧凑公共后缀（Compact PSL）前缀树，阻断向 `.com`/`.co.uk`/`.com.cn`/`.github.io`/`.vercel.app` 等公共后缀写入超级 Cookie；
- 严格隔离网络与 JS 视图：`document.cookie` 隐藏全部 `HttpOnly` 条目且禁止 JS 覆写同源 `HttpOnly` Cookie；
- 默认单域 150 条、全局 4096 条、单条上限 4096 字节，超限时按 RFC 6265 优先级（过期 → 非 Secure → LRU）淘汰。

### 2.2 Origin 分区 Storage 与轻量持久化（`.webrs`）

- `webr_session_t` 按 `Origin (scheme://host:port)` 哈希分区维护 `localStorage`（同源跨页共享，单源默认 5 MB）与 `sessionStorage`（单页隔离，默认 5 MB）；
- 核心库默认纯内存运行零磁盘写入；支持通过 `webr_session_export_state` / `import_state` 或 `webr_host_hooks_t.persist_state` 读写版本化紧凑二进制快照 `.webrs` 或标准 JSON State Bundle；
- 可选编译期开关 `-DWEBR_ENABLE_SQLITE=ON`（动态链接系统 `libsqlite3.so.0`）供独立大状态池场景选用。

### 2.3 Identity Relay（受控登录态中继，原生对接 AIOS Vault）

为杜绝将用户明文密码或长期 Cookie 暴露进 LLM Prompt 上下文，WebR 原生支持双模式 Identity Relay：
1. **静态作用域注入（`webr_session_add_identity_grant`）**：宿主指定 `allowed_origins[]` 白名单、托管 Cookie 或 `Authorization` Header，并强制开启 `redact_from_js = true`（作为 `HttpOnly` 注入，第三方 JS 不可读）与 `redact_from_apir = true`（APIR 与诊断日志自动脱敏）；
2. **动态凭据解析（`webr_host_hooks_t.resolve_identity`）**：面向 **AIOS Credential Vault** 深度集成，每次向受管 Origin 发起请求（或遇到 `401` 刷新令牌）时，回调 AIOS 按需签发短期凭据并自动附带，跨出白名单 Origin 立即自动停止注入。

---

## 3. C11 / C17 公共 ABI 规范（`include/webr/webr.h`）

`libwebr` 对外采用**双轨数据面**设计（已冻结）：
- **FFI / IPC 友好轨道**：APIR、Action、Handoff 与配置策略支持 JSON 字节缓冲接口（`*_json`），Rust / Python / Go / Node 可在数十行代码内完成零摩擦绑定；
- **原生 C / AIOS 零拷贝轨道**：同步暴露不透明句柄 `webr_snapshot_t` 与轻量只读视图结构体 `webr_agent_node_view_t`，让 C/Rust/Zig 编写的 AIOS 运行时在进程内嵌时直接遍历 APIR 树而**零 JSON 序列化/反序列化开销**（新增代码仅 ~3 KB）。

### 3.1 ABI 稳定性铁律

1. 全部核心对象为不透明指针（Opaque Pointers）；全部入参配置结构体首字段为 `uint32_t struct_size`；
2. 所有由 `libwebr` 分配的动态缓冲 `webr_buf_t` 必须由 `webr_buf_free()` 释放；
3. `libwebr.so` 使用 `-fvisibility=hidden` 与 `webr.map` 版本脚本，**100% 仅导出 `webr_*` 符号**，绝不泄漏 Lexbor / QuickJS-NG / yyjson 内部符号。

### 3.2 核心头文件契约规范（设计规范，非最终实现代码）

```c
#ifndef WEBR_H
#define WEBR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WEBR_ABI_VERSION 0x00010000u /* v1.0.0 */

/* 不透明对象句柄 */
typedef struct webr_engine   webr_engine_t;
typedef struct webr_session  webr_session_t;
typedef struct webr_page     webr_page_t;
typedef struct webr_snapshot webr_snapshot_t;

typedef uint64_t webr_node_id_t;

/* 统一返回状态码 */
typedef enum webr_status {
    WEBR_OK                         = 0,
    WEBR_ERR_INVALID_ARG            = 1,
    WEBR_ERR_OOM                    = 2,
    WEBR_ERR_RESOURCE_LIMIT         = 3,
    WEBR_ERR_TIMEOUT                = 4,
    WEBR_ERR_CANCELLED              = 5,
    WEBR_ERR_NETWORK                = 6,
    WEBR_ERR_SSRF_BLOCKED           = 7,
    WEBR_ERR_POLICY_DENIED          = 8,  /* AIOS / 宿主策略拒绝 */
    WEBR_ERR_STALE_NODE             = 9,
    WEBR_ERR_NOT_FOUND              = 10,
    WEBR_ERR_AMBIGUOUS_TARGET       = 11,
    WEBR_ERR_NOT_VISIBLE            = 12,
    WEBR_ERR_DISABLED               = 13,
    WEBR_ERR_JS_EXCEPTION           = 14,
    WEBR_STATUS_CONFIRMATION_REQ    = 15, /* WebMCP consequentialHint 需确认 */
    WEBR_STATUS_ESCALATION_REQUIRED = 16, /* 需升级至 Tier-2 完整浏览器 */
    WEBR_ERR_INTERNAL               = 255
} webr_status_t;

typedef enum webr_tier_policy {
    WEBR_TIER_AUTO      = 0,
    WEBR_TIER_ZERO_ONLY = 1,
    WEBR_TIER_FORCE_JS  = 2
} webr_tier_policy_t;

typedef enum webr_escalation_reason {
    WEBR_ESC_NONE        = 0,
    WEBR_ESC_CHALLENGE   = 1,
    WEBR_ESC_CANVAS_UI   = 2,
    WEBR_ESC_AUTH_POPUP  = 3,
    WEBR_ESC_MISSING_API = 4,
    WEBR_ESC_JS_CRASH    = 5
} webr_escalation_reason_t;

typedef struct webr_buf {
    char  *data;
    size_t len;
} webr_buf_t;

typedef struct webr_str_view {
    const char *ptr;
    size_t      len;
} webr_str_view_t;

typedef struct webr_error_info {
    webr_status_t            code;
    webr_escalation_reason_t escalation_reason;
    int32_t                  http_status;
    const char              *message;
    const char              *detail_json;
} webr_error_info_t;

/* 可选自定义传输层前向声明（详见 §1.1） */
typedef struct webr_transport_vtable webr_transport_vtable_t;

/* --------------------------------------------------------------------------
 * AIOS / 宿主治理钩子表（所有字段可选，NULL 表示采用 WebR 内置默认行为）
 * -------------------------------------------------------------------------- */
typedef struct webr_host_hooks {
    uint32_t struct_size;
    void    *user_data;

    /* 1. 外网 URL / IP 访问仲裁：返回 true 放行，false 阻断（WEBR_ERR_POLICY_DENIED） */
    bool (*policy_check_url)(void *ud, const char *url, const char *resolved_ip, const char *method);

    /* 2. 可选传输层接管（AIOS 代理网关 / 零外网沙箱）：非 NULL 时替代内置传输后端 */
    const webr_transport_vtable_t *transport_override;

    /* 3. 动态凭据中继（对接 AIOS Vault）：按需返回待附带的 Authorization/Cookie 补丁 JSON */
    webr_status_t (*resolve_identity)(void *ud, const char *origin, bool is_retry_401, webr_buf_t *out_headers_json);

    /* 4. 高风险操作确认（如 WebMCP consequentialHint=true）：返回 true 允许执行 */
    bool (*confirm_action)(void *ud, const char *page_url, const char *summary_json, size_t len);

    /* 5. 可选状态持久化钩子（对接 AIOS 状态存储）：session 变更或销毁时同步 .webrs/JSON 快照 */
    webr_status_t (*persist_state)(void *ud, const char *session_key, const char *state_json, size_t len);

    /* 6. 可选沙箱进入回调（用于独立 process 模式下注入 AIOS / 自定义隔离逻辑） */
    int (*sandbox_enter)(void *ud);

    /* 7. 可选结构化审计与遥测上报（网络请求、升级事件、JS 异常） */
    void (*on_telemetry)(void *ud, const char *event_name, const char *payload_json, size_t len);
} webr_host_hooks_t;

typedef struct webr_engine_config {
    uint32_t               struct_size;
    uint32_t               abi_version;
    const char            *user_agent;
    const char            *ca_bundle_path;        /* NULL 使用系统默认 CA */
    const char            *proxy_url;
    bool                   block_private_ips;     /* 默认 true（SSRF 防护） */
    size_t                 default_js_mem_limit;  /* 默认 32 MiB */
    size_t                 default_doc_mem_limit; /* 默认 24 MiB */
    uint32_t               default_timeout_ms;    /* 默认 15000 ms */
    const webr_host_hooks_t *host_hooks;          /* 可选 AIOS / 宿主治理钩子 */
} webr_engine_config_t;

/* 1. 引擎与会话生命周期 */
void          webr_engine_config_init(webr_engine_config_t *cfg);
webr_status_t webr_engine_create(const webr_engine_config_t *cfg, webr_engine_t **out_engine);
void          webr_engine_destroy(webr_engine_t *engine);

webr_status_t webr_session_create(webr_engine_t *engine, webr_session_t **out_session);
void          webr_session_destroy(webr_session_t *session);
void          webr_session_cancel(webr_session_t *session); /* 线程安全，eventfd 唤醒 */

webr_status_t webr_session_export_state(webr_session_t *session, bool include_secrets, webr_buf_t *out_json);
webr_status_t webr_session_import_state(webr_session_t *session, const char *state_json, size_t len);
webr_status_t webr_session_add_identity_grant(webr_session_t *session, const char *grant_json, size_t len);

/* 2. 页面导航 */
webr_status_t webr_page_create(webr_session_t *session, webr_page_t **out_page);
void          webr_page_destroy(webr_page_t *page);

typedef struct webr_nav_opts {
    uint32_t           struct_size;
    webr_tier_policy_t tier_policy;
    const char        *wait_until;      /* "domcontentloaded" | "load" | "networkidle" */
    uint32_t           timeout_ms;
    bool               load_stylesheets;/* 默认 true */
} webr_nav_opts_t;

webr_status_t webr_page_navigate(webr_page_t *page, const char *url, const webr_nav_opts_t *opts);

/* 3. 双轨 APIR 快照：零拷贝只读 C 视图 + FFI 友好 JSON 导出 */
typedef struct webr_snapshot_opts {
    uint32_t    struct_size;
    const char *mode;           /* "full" | "interactive_only" | "reader" */
    uint64_t    since_epoch;    /* 0 为全量，>0 请求增量 APIR Delta */
    const char *scope_ref;
    uint32_t    max_nodes;      /* 默认 512 */
    uint32_t    max_text_chars; /* 默认 16000 */
    bool        include_forms;
    bool        include_structured_data;
    bool        include_tools;
} webr_snapshot_opts_t;

typedef struct webr_agent_node_view {
    webr_node_id_t source_node;
    uint32_t       ref_id;
    uint32_t       parent_idx;
    uint32_t       first_child;
    uint32_t       next_sibling;
    uint8_t        role;
    uint8_t        heading_level;
    uint16_t       actions;
    uint16_t       states;
    webr_str_view_t name;
    webr_str_view_t value;
    webr_str_view_t text;
} webr_agent_node_view_t;

/* 轨道 A：零拷贝只读快照句柄（供 C / AIOS 进程内高速遍历，也可随时转 JSON） */
webr_status_t webr_page_snapshot(webr_page_t *page, const webr_snapshot_opts_t *opts, webr_snapshot_t **out_snap);
uint64_t      webr_snapshot_dom_epoch(const webr_snapshot_t *snap);
size_t        webr_snapshot_node_count(const webr_snapshot_t *snap);
bool          webr_snapshot_get_node(const webr_snapshot_t *snap, size_t idx, webr_agent_node_view_t *out_view);
webr_status_t webr_snapshot_to_json(const webr_snapshot_t *snap, webr_buf_t *out_json);
void          webr_snapshot_destroy(webr_snapshot_t *snap);

/* 轨道 B：一步式 JSON 快捷接口（供 Python / Go / Node / REST 零摩擦调用） */
webr_status_t webr_page_snapshot_json(webr_page_t *page, const webr_snapshot_opts_t *opts, webr_buf_t *out_json);

/* 4. 无渲染动作、WebMCP 工具与受控 JS 求值 */
webr_status_t webr_page_act_json(webr_page_t *page, const char *action_json, size_t len, webr_buf_t *out_result_json);
webr_status_t webr_page_call_tool(webr_page_t *page, const char *tool_name, const char *args_json,
                                  size_t args_len, bool allow_consequential, webr_buf_t *out_result_json);
webr_status_t webr_page_eval_js(webr_page_t *page, const char *script, size_t len, webr_buf_t *out_json);

/* 5. Tier-2 Handoff 导出 */
webr_status_t webr_page_export_handoff(webr_page_t *page, bool include_secrets, webr_buf_t *out_json);

/* 6. 低层事件循环嵌入接口（供 AIOS 调度器 / Rust tokio / Python asyncio 集成） */
int           webr_session_get_epoll_fd(webr_session_t *session);
webr_status_t webr_session_poll_once(webr_session_t *session, int timeout_ms);

/* 7. 错误检索与内存释放 */
const webr_error_info_t *webr_session_last_error(const webr_session_t *session);
void                     webr_buf_free(webr_buf_t *buf);

#ifdef __cplusplus
}
#endif
#endif /* WEBR_H */
```

---

## 4. 本地 HTTP / WebSocket 守护进程协议（`webrd`）

`webrd` 是静态链接 `libwebr.a` 的单可执行本地多会话守护进程（`minimal` 目标体积 **1.35–1.90 MB**），提供类似“极简 Agent-CDP”的实时双工控制能力。

### 4.1 三种部署与隔离模式（面向 AIOS 与独立 Linux 沙箱）

```mermaid
flowchart LR
    Client["Agent / AIOS / SDK (HTTP REST + WS JSON-RPC)"] --> Listener["webrd Master (epoll + 自研 HTTP/1.1 & WS 解析器)"]
    Listener --> Auth["Bearer Token / UDS PeerCred + Origin 校验"]
    Auth --> Router["Session Router"]

    subgraph ModeE["模式 1：WEBRD_ISOLATION=external (AIOS 托管隔离)"]
        E1["直接运行于 AIOS 提供的沙箱与策略代理内 (零嵌套冲突)"]
    end

    subgraph ModeT["模式 2：WEBRD_ISOLATION=thread (默认低延迟模式)"]
        T1["Session Thread #1 (libwebr + epoll)"]
        T2["Session Thread #2 (libwebr + epoll)"]
    end

    subgraph ModeP["模式 3：WEBRD_ISOLATION=process (独立多租户强容错)"]
        P1["Worker Process #1 (fork + NO_NEW_PRIVS + RLIMIT + 可选 seccomp-bpf)"]
        P2["Worker Process #2 (fork + NO_NEW_PRIVS + RLIMIT + 可选 seccomp-bpf)"]
    end

    Router -.-> ModeE
    Router -.-> ModeT
    Router -.-> ModeP
```

- **`thread`（容器/AIOS 沙箱内默认）**：每个 Session 运行于独立线程，无锁 MPSC + `eventfd` 调度，冷启动 < 1 ms，完全避免在容器或 AIOS 内部发生嵌套沙箱权限冲突；
- **`external`（AIOS 显式托管模式）**：单会话/受控并发直通模式，不自行执行任何特权/沙箱系统调用，完整依赖外层 AIOS 容器/沙箱边界与策略钩子；
- **`process`（独立宿主机强容错模式，不依赖 Landlock）**：每 Session 由 Master `fork()` 独立 Worker 子进程，启用 `PR_SET_NO_NEW_PRIVS` + `RLIMIT_AS`/`RLIMIT_CPU`/`RLIMIT_NOFILE` + 可选 `--enable-seccomp`（基础 `seccomp-bpf` 白名单，或由 `sandbox_enter` 钩子接管），通过 `AF_UNIX` `socketpair` 通信，确保单页极端异常或 OOM 绝不影响其他并发会话。

### 4.2 监听与本地安全基线

- **默认监听**：当前用户私有 Unix Domain Socket（`/run/user/$UID/webrd.sock`，权限 `0600`）；
- **TCP 本地模式**：显式 `--listen 127.0.0.1:9233` 时自动生成 256-bit 随机 `WEBRD_TOKEN`，强制校验 `Authorization: Bearer <token>`；
- **防 DNS Rebinding 与 CSWSH**：强制校验 `Host` 仅限本地回环，WebSocket 握手拒绝携带外部网页 `Origin` 头的连接；默认禁止监听 `0.0.0.0`。

### 4.3 控制面 HTTP REST API（`/v1`）

| 方法与路径 | 说明 |
| :--- | :--- |
| `GET /v1/health` | 返回版本、构建 Profile（含 CJK 标志）、隔离模式、活跃 Session/Page 数、总 RSS |
| `POST /v1/sessions` | 创建新隔离会话（代理、UA、内存/超时配额、初始 Identity Grants）→ `{ session_id }` |
| `DELETE /v1/sessions/{sid}` | 销毁会话并回收线程/子进程与全部内存 |
| `GET /v1/sessions/{sid}/state` | 导出会话状态快照（默认 `?include_secrets=false` 脱敏） |
| `POST /v1/sessions/{sid}/state` | 导入会话状态（支持 Tier-2 完整浏览器登录态回灌） |
| `POST /v1/sessions/{sid}/pages` | 打开新页面 → `{ page_id }` |
| `DELETE /v1/pages/{pid}` | 关闭页面并销毁文档与 QuickJS Runtime |
| `POST /v1/pages/{pid}/navigate` | 导航到 URL（支持 `tier_policy`, `wait_until`, `timeout_ms`, `return_snapshot`） |
| `POST /v1/pages/{pid}/snapshot` | 获取全量 APIR v1 或基于 `since_epoch` 的增量 APIR Delta |
| `POST /v1/pages/{pid}/act` | 执行单个或批处理动作序列，返回 ActionResult + 可选 APIR Delta |
| `POST /v1/pages/{pid}/tools/{name}` | 调用当前页面注册的 WebMCP 工具（支持 `allow_consequential`） |
| `POST /v1/pages/{pid}/eval` | 在 Tier 1 执行受控 JS 表达式并返回 JSON |
| `GET /v1/pages/{pid}/handoff` | 导出 Tier-2 浏览器升级 Handoff Bundle |

### 4.4 实时双工 WebSocket RPC 协议（`/v1/ws`，JSON-RPC 2.0）

内置零依赖 RFC 6455 WebSocket 服务端（~18 KB C11 代码），支持单连接多会话多路复用与实时事件推送。

#### 客户端 → 服务端方法列表

| JSON-RPC Method | 参数要点 | 返回结果 |
| :--- | :--- | :--- |
| `session.create` / `session.destroy` | 会话配置 / `session_id` | `{ session_id }` / `{ ok: true }` |
| `session.importState` / `session.exportState` | `session_id`, 状态包 | 状态摘要 / State JSON |
| `page.create` / `page.destroy` | `session_id` / `page_id` | `{ page_id }` / `{ ok: true }` |
| `page.navigate` | `{ page_id, url, tier_policy, wait_until, return_snapshot }` | 导航状态 + Tier + 可选 APIR |
| `page.snapshot` | `{ page_id, mode, since_epoch, scope_ref, max_nodes }` | APIR v1 全量或 Delta |
| `page.act` | `{ page_id, op, locator, value, mode, settle_quiet_ms, return_delta }` | ActionResult + APIR Delta |
| `page.callTool` | `{ page_id, name, arguments, allow_consequential }` | WebMCP 工具输出或 `CONFIRMATION_REQ` |
| `page.subscribe` | `{ page_id, events: ["domDelta", "navigated", "webmcpToolsChanged", "escalationRequired", "console", "network"] }` | `{ subscribed: [...] }` |
| `page.cancel` | `{ page_id }` | 立即通过 `eventfd` 中断当前导航或脚本 |

#### 服务端 → 客户端异步推送通知（Notifications）

```json
{ "jsonrpc": "2.0", "method": "page.domDelta", "params": { "page_id": "p_01", "from_epoch": 17, "to_epoch": 21, "added": [...], "updated": [...], "removed": [...] } }
{ "jsonrpc": "2.0", "method": "page.webmcpToolsChanged", "params": { "page_id": "p_01", "url": "https://shop.example.com/checkout", "tools": [...] } }
{ "jsonrpc": "2.0", "method": "page.escalationRequired", "params": { "page_id": "p_01", "reason": "WEBR_ESC_CHALLENGE", "url": "...", "handoff_available": true } }
```

#### 标准错误码映射（JSON-RPC `error.code`）

- `-32001`: `STALE_NODE`
- `-32002`: `NOT_FOUND` / `AMBIGUOUS_TARGET`
- `-32003`: `NOT_VISIBLE` / `DISABLED`
- `-32004`: `TIMEOUT` / `CANCELLED`
- `-32005`: `RESOURCE_LIMIT` / `OOM`
- `-32006`: `SSRF_BLOCKED` / `POLICY_DENIED` / `NETWORK`
- `-32007`: `CONFIRMATION_REQUIRED`（WebMCP `consequentialHint=true`）
- `-32008`: `ESCALATION_REQUIRED`（`error.data` 附带原因与 Handoff 摘要）
