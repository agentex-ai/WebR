# RFC-0003：语义引擎（APIR）、多源结构化提取、双模交互与 Tier-2 浏览器升级

- **RFC 编号**：0003
- **标题**：Semantic Engine (APIR v1), Multi-Source Extractors, WebMCP Adapter, Dual-Mode Action Resolver & Tier-2 Escalation Protocol
- **状态**：Frozen v1.0-rc1
- **关联文档**：[RFC-0001](./RFC-0001-core-architecture.md) · [RFC-0002](./RFC-0002-dom-js-eventloop.md) · [RFC-0004](./RFC-0004-network-state-protocol.md)

---

## 1. 设计理念：把网页编译成“Agent 可理解的状态与工具”

传统浏览器把 HTML 编译成视觉像素树（Render Tree / Layer Tree）；**WebR** 把网页实时投影为 **APIR（Agent Page Intermediate Representation）**——一种既极度节省 LLM Token（相比原始 HTML 平均压缩 **10x–30x**），又保留完整状态、可执行动作与精确底层节点回指的结构化中间表示。

同时，WebR 将“网页文档”、“动态程序”、“结构化协议（JSON-LD/Form/RSS/Sitemap）”与“声明式工具（WebMCP）”统一收口在同一套状态与调用模型之下。

---

## 2. APIR v1 正式数据模型

### 2.1 C11 紧凑内存表示（Scratch Arena 分配 & 零拷贝原生视图基础）

APIR 快照在单次 `webr_page_snapshot()` 调用时分配于 Scratch Arena 中，采用扁平数组 + 索引引用（既可直接供 C / AIOS 进程内零拷贝遍历 `webr_snapshot_t`，也可按需通过 `yyjson` 序列化为标准 JSON）：

```c
typedef uint8_t webr_role_t;

enum {
    WEBR_ROLE_DOCUMENT = 0,
    WEBR_ROLE_MAIN, WEBR_ROLE_NAVIGATION, WEBR_ROLE_BANNER, WEBR_ROLE_CONTENTINFO,
    WEBR_ROLE_REGION, WEBR_ROLE_SEARCH, WEBR_ROLE_FORM, WEBR_ROLE_DIALOG, WEBR_ROLE_ALERT,
    WEBR_ROLE_HEADING, WEBR_ROLE_PARAGRAPH, WEBR_ROLE_TEXT, WEBR_ROLE_LIST, WEBR_ROLE_LISTITEM,
    WEBR_ROLE_TABLE, WEBR_ROLE_ROW, WEBR_ROLE_CELL, WEBR_ROLE_COLUMNHEADER,
    WEBR_ROLE_LINK, WEBR_ROLE_BUTTON, WEBR_ROLE_TEXTBOX, WEBR_ROLE_SEARCHBOX,
    WEBR_ROLE_PASSWORD, WEBR_ROLE_CHECKBOX, WEBR_ROLE_RADIO, WEBR_ROLE_COMBOBOX,
    WEBR_ROLE_OPTION, WEBR_ROLE_TAB, WEBR_ROLE_TABPANEL, WEBR_ROLE_MENU, WEBR_ROLE_MENUITEM,
    WEBR_ROLE_IMG, WEBR_ROLE_GENERIC_INTERACTIVE
};

/* 可执行动作位掩码 */
enum {
    WEBR_ACT_NONE   = 0,
    WEBR_ACT_CLICK  = 1u << 0,
    WEBR_ACT_FILL   = 1u << 1,
    WEBR_ACT_SELECT = 1u << 2,
    WEBR_ACT_CHECK  = 1u << 3,
    WEBR_ACT_SUBMIT = 1u << 4,
    WEBR_ACT_FOCUS  = 1u << 5,
    WEBR_ACT_EXPAND = 1u << 6
};

/* 语义状态位掩码 */
enum {
    WEBR_STATE_DISABLED  = 1u << 0,
    WEBR_STATE_READONLY  = 1u << 1,
    WEBR_STATE_REQUIRED  = 1u << 2,
    WEBR_STATE_CHECKED   = 1u << 3,
    WEBR_STATE_SELECTED  = 1u << 4,
    WEBR_STATE_EXPANDED  = 1u << 5,
    WEBR_STATE_FOCUSED   = 1u << 6,
    WEBR_STATE_INVALID   = 1u << 7,
    WEBR_STATE_UNTRUSTED = 1u << 8   /* 外部用户输入/UGC 区域，提示上游防提示词注入 */
};

typedef struct webr_str {
    const char *ptr;
    size_t      len;
} webr_str_t;

typedef struct webr_agent_node {
    webr_node_id_t source_node;    /* 64-bit 代际句柄，精确回指 Canonical Live DOM */
    uint32_t       ref_id;         /* 短句柄序号（JSON 编码为 "n42"） */
    uint32_t       parent_idx;     /* APIR 数组内父下标（UINT32_MAX 为根） */
    uint32_t       first_child;    /* 子链表头下标 */
    uint32_t       next_sibling;   /* 兄弟链表下标 */
    webr_role_t    role;
    uint8_t        heading_level;  /* 仅 HEADING 有效：1..6 */
    uint16_t       actions;        /* WEBR_ACT_* 位掩码 */
    uint16_t       states;         /* WEBR_STATE_* 位掩码 */
    uint16_t       _pad;
    webr_str_t     name;           /* Accessible Name（Arena 切片） */
    webr_str_t     value;          /* 表单当前值 / 链接规范化 href */
    webr_str_t     text;           /* 折叠后的紧凑正文文本（有长度上限） */
} webr_agent_node_t;
```

### 2.2 APIR v1 JSON 线协议格式

经 `yyjson` 序列化后的标准 JSON 输出（兼顾机器解析与 LLM 低 Token 消耗，省略默认/空字段）：

```json
{
  "apir_version": "1.0",
  "page": {
    "url": "https://shop.example.com/product/42",
    "canonical_url": "https://shop.example.com/product/42",
    "title": "Mechanical Keyboard - Example Shop",
    "lang": "en",
    "http_status": 200,
    "tier": 1,
    "dom_epoch": 17,
    "focused_ref": "n18",
    "content_origin": "untrusted_web"
  },
  "nodes": [
    { "ref": "n1",  "role": "navigation", "name": "Main", "children": ["n2", "n3"] },
    { "ref": "n2",  "role": "link", "name": "Cart (2)", "href": "/cart", "actions": ["click"] },
    { "ref": "n10", "role": "main", "children": ["n11", "n15", "n18", "n19"] },
    { "ref": "n11", "role": "heading", "level": 1, "name": "Mechanical Keyboard" },
    { "ref": "n15", "role": "text", "text": "$129.00 · In stock" },
    { "ref": "n18", "role": "combobox", "name": "Switch Type", "value": "brown", "options": ["red", "brown", "blue"], "actions": ["select"] },
    { "ref": "n19", "role": "button", "name": "Add to Cart", "actions": ["click"] }
  ],
  "forms": [
    {
      "ref": "n17",
      "action": "https://shop.example.com/cart/add",
      "method": "POST",
      "enctype": "application/x-www-form-urlencoded",
      "fields": [
        { "ref": "n18", "name": "switch", "type": "select", "value": "brown", "required": true },
        { "name": "_csrf", "type": "hidden", "present": true }
      ],
      "submit_ref": "n19"
    }
  ],
  "tools": [
    {
      "source": "webmcp",
      "name": "addToCart",
      "description": "Add current product variant to shopping cart",
      "inputSchema": {
        "type": "object",
        "properties": { "sku": { "type": "string" }, "qty": { "type": "integer", "minimum": 1 } },
        "required": ["sku"]
      },
      "annotations": {
        "readOnlyHint": false,
        "untrustedContentHint": false,
        "consequentialHint": false
      }
    }
  ],
  "structured_data": {
    "json_ld": [ { "@type": "Product", "name": "Mechanical Keyboard", "offers": { "price": "129.00", "priceCurrency": "USD" } } ],
    "open_graph": { "title": "Mechanical Keyboard", "type": "product" }
  },
  "diagnostics": {
    "truncated": false,
    "omitted_nodes": 0,
    "js_errors": [],
    "missing_api_hits": {},
    "escalation": null
  }
}
```

> **安全细节**：`<input type="hidden">` 字段（如 `_csrf`）在 `forms` 摘要中仅暴露 `name` 与 `present: true`，提交表单时引擎内部从 Live DOM 自动携带完整值；`<input type="password">` 永远以 `masked: true` 掩码输出，绝不回显明文密码。

### 2.3 增量快照（APIR Delta / Diff）

在多轮 Agent 交互循环中，客户端可在 `snapshot(since_epoch = 17)` 中携带上次看到的 `dom_epoch`：
- 若当前 `dom_epoch == since_epoch`：直接返回 `{"unchanged": true, "dom_epoch": 17}`；
- 若 Mutation Journal 未溢出且变更比例 < 35%：返回精简 `delta` 结构：
  ```json
  {
    "apir_version": "1.0",
    "mode": "delta",
    "from_epoch": 17,
    "to_epoch": 21,
    "url": "https://shop.example.com/product/42",
    "added": [ { "parent_ref": "n10", "node": { "ref": "n45", "role": "alert", "text": "Added to cart!" } } ],
    "updated": [ { "ref": "n2", "name": "Cart (3)" } ],
    "removed": []
  }
  ```
- 若发生跨页导航或 Journal 溢出（大范围重渲染）：自动回退为 `mode: "full"` 全量快照。

---

## 3. 语义折叠算法、AccName 与多源协议提取

### 3.1 语义折叠规则（Semantic Folding Algorithm）

从 Canonical Live DOM 向 APIR 投影时执行单遍深度优先遍历（DFS），遵循四条严格规则：

1. **不可见子树立即剪枝**：
   - 跳过 `<script>`、`<style>`、`<noscript>`、`<template>`、`<svg>` 非文本装饰图形（保留带 `aria-label`/`<title>` 或内部可交互的 `<svg>`）；
   - 依据 RFC-0002 Min-Style 结果：遇到 `display: none`、`[hidden]`、`aria-hidden="true"`、`content-visibility: hidden`、`inert` 立即剪枝整棵子树；
   - `visibility: hidden` 跳过当前节点但继续递归子节点（因为后代可通过 `visibility: visible` 恢复可见）。
2. **绝不误折叠可交互容器（Critical Rule）**：
   以下任一条件满足的通用元素（如 `<div>`/`<span>`/`<li>`）**禁止折叠**，必须保留节点并赋予对应角色与动作：
   - 拥有显式有效 ARIA `role`（非 `none`/`presentation`）；
   - `slot->flags & WEBR_NF_HAS_CLICK_LISTENER`（已绑定 `click`/`pointerdown`/`mousedown` 或 `onclick`）；
   - 具有 `tabindex >= 0`、`contenteditable="true"` 或计算样式 `cursor: pointer` 且包含文本/图标子内容；
   - 为表单关联控件或包含明确的地标标签（`aria-label`/`aria-labelledby`）。
3. **透明包装器折叠（Wrapper Flattening）**：
   - 既非地标（`main`/`nav`/`dialog`/`form`/`table`/`list`）、非交互节点、又无独立语义角色与标签的 `<div>`/`<span>`/`<section>`（无标题）会被**透明穿透**：其子节点直接提升挂载到最近语义祖先；
   - 相邻纯文本节点合并，并执行 WHATWG 空白归一化（折叠连续换行/制表符/多空格为单空格，剔除纯空白文本节点）。
4. **Token 预算裁剪（Budget-Aware Pruning）**：
   - 支持快照选项：`scope_ref` / `scope_selector`（仅投影指定子树）、`mode: "interactive_only" | "reader" | "full"`、`max_nodes`（默认 512）、`max_text_chars`（默认 16,000）；
   - 超出预算时优先保留：当前焦点节点及祖先、`<dialog>`/`[role="alert"]`、所有可交互控件、主地标 `<main>`/`<article>` 内容，优先截断冗余页脚/侧边栏长列表，并在 `diagnostics.truncated = true` 与 `omitted_nodes` 中如实报告。

### 3.2 简化版 AccName 1.2 计算顺序

对每个语义节点计算其 `name`，按以下优先级短路求值（防环深度上限 8）：
1. `aria-labelledby`（按空格分隔 ID 依次拼接目标元素文本）；
2. `aria-label`；
3. 原生关联标签：表单控件查找 `<label for="id">` 或祖先 `<label>`；`<img>` 取 `alt`；`<fieldset>` 取首个 `<legend>`；`<table>` 取 `<caption>`；
4. `placeholder` / `title` 属性（仅当上述均为空时作为控件回退名）；
5. 可见子树文本内容拼接（用于 `<button>`、`<a>`、`<h1..h6>`、`<option>`、`role="tab"` 等），截断上限 256 字节。

### 3.3 多源能力提取器（WebR 统一协议层）

| 输入形态 | 提取器 | 核心能力与安全边界 |
| :--- | :--- | :--- |
| **HTML Forms** | `ext_form` | 提取 `action`（解析为绝对 URL）、`method`、`enctype`、全部关联字段（含 `form="id"`）、HTML5 约束（`required`/`pattern`/`min`/`max`/`maxlength`）及提交按钮 |
| **JSON-LD / Meta** | `ext_structured` | 解析 `<script type="application/ld+json">`（`yyjson` 校验，单块上限 256 KB）、OpenGraph (`og:*`)、Twitter Card、`rel="canonical|next|prev|alternate"` |
| **RSS / Atom / Sitemap** | `ext_feed` | 当响应 `Content-Type` 为 RSS/Atom 或 XML Sitemap 时，绕过 HTML 管线，直接流式输出结构化 `entries[]` / `urls[]` |
| **SSR Hydration 数据（只读）** | `ext_ssr_data` | 安全只读提取页面内嵌公开首屏数据脚本（如 `__NEXT_DATA__`、`__NUXT_DATA__`）顶层摘要；**严格声明**：仅用于加速只读理解，绝不据此伪造未公开接口绕过访问控制 |
| **WebMCP 工具** | `ext_webmcp` | 原生实现 W3C WebMCP 宿主接口（见 §3.4） |

### 3.4 W3C WebMCP Native Tool Adapter

WebR 在 Tier 1 JS 环境中原生暴露 **`document.modelContext`**（并挂载 **`navigator.modelContext`** 兼容别名），支持 `registerTool(toolDef)`、`unregisterTool(name)`、`provideContext({ tools })` 与 `clearContext()`。

**WebMCP 调用与 AIOS / 宿主安全仲裁**：
- 宿主通过 `webr_page_call_tool(page, tool_name, args_json, ...)` 触发页面注册的 `execute(args)`，完整复用当前登录态与前端状态；
- **强约束 `annotations` 处理**：
  - `readOnlyHint: true`：允许 Agent 自动调用；
  - `untrustedContentHint: true`：返回值标注 `content_origin: "untrusted_tool_output"`；
  - `consequentialHint: true`（支付、下单、不可逆删除）：
    - 若引擎已注册 AIOS 宿主钩子 `webr_host_hooks_t.confirm_action`（见 RFC-0004 §3.2），同步交由 AIOS 权限仲裁器审批放行或拒绝；
    - 否则默认拦截执行并返回 `WEBR_STATUS_CONFIRMATION_REQ` 及工具调用摘要，直至宿主显式传入 `allow_consequential = true`。

---

## 4. 无渲染双模交互引擎（Action Resolver）

### 4.1 统一目标定位器（Locator）

1. **稳定句柄定位（首选）**：`ref: "n19"` → `O(1)` 解析回 `webr_node_id_t` 并校验 `doc_seq` 与 `gen`。节点已删或页已跳转时立即返回 `WEBR_ERR_STALE_NODE`（绝不误点）。
2. **语义查询定位**：`{ role: "button", name: "Add to Cart", exact: false, nth: 0, within_ref: "n10" }` → 在最新 APIR 投影中匹配；匹配多个且未指定 `nth` 时返回 `WEBR_ERR_AMBIGUOUS_TARGET` 及候选列表。
3. **CSS Selector 定位**：`selector: "form.checkout button[type=submit]"` → 直连 Lexbor `selectors`。

**前置可交互性校验（Actionability Pre-Check）**：执行前校验节点仍在文档树中（`IN_TREE`）、Min-Style 可见（非 `display:none`/`visibility:hidden`/`pointer-events:none`）、非 `disabled` 且非 `inert`，否则返回明确错误码（`WEBR_ERR_NOT_VISIBLE` / `WEBR_ERR_DISABLED`）。

### 4.2 双执行模式：Semantic Action vs. Browser-like Input

| 模式 | 适用场景 | 执行机制 |
| :--- | :--- | :--- |
| **Mode A：Semantic Action** | Tier 0 纯 HTML 页面；或 WebMCP 工具调用；或原生 `<a href>` / 纯 HTML `<form>` 提交（无 JS 拦截监听器） | **零 JS 开销直连协议层**：`click` 链接直接 GET 导航；`fill`/`select`/`check` 更新 `webr_node_slot_t` 脏值；`submit` 按 WHATWG 表单算法序列化（`urlencoded`/`multipart`）携带 Cookie 与隐含字段直接发起 HTTP 请求。 |
| **Mode B：Browser-like Input Sequence** | Tier 1 JS 已激活页面；或目标节点绑定 `onclick` / 无纯 HTML `action`（先自动热晋升 Tier 1 并 Hydrate） | **严格按浏览器规范派发完整 DOM 事件序列**，置位临时用户激活态（Transient User Activation，有效窗 5 秒）与 `event.isTrusted = true`。 |

#### Mode B 标准事件派发序列

1. **`click(locator)`**：
   - 解析 `<label>` 转发目标后，按 **Capture → Target → Bubble** 完整派发：
     `pointerdown` → `mousedown` →（旧焦点 `blur`/`focusout`，切换 `document.activeElement`，新焦点 `focus`/`focusin`）→ `pointerup` → `mouseup` → `click`；
   - 若 `!defaultPrevented`，执行原生默认行为（checkbox/radio 翻转并触发 `input`+`change`、`<a href>` 导航或 `hashchange`、`<button type="submit">` 触发所属 `<form>` 的 `submit`、`<details><summary>` 翻转 `open` 并派发 `toggle`）。
2. **`fill(locator, text, { clear_first: true, key_by_key: false })`**：
   - 切换焦点后，通过原型原生值 setter（React/Vue 受控组件兼容）更新 `slot->dirty_value`；
   - 默认派发 `beforeinput` → 更新值 → `input`（`InputEvent { inputType: "insertText", data: text, bubbles: true }`）→ 可选 `change`；开启 `key_by_key` 时逐字派发 `keydown` → `beforeinput` → `input` → `keyup`。
3. **`select(locator, values[])`**：更新 `<option>` 选中状态与 `<select>.value` → 派发 `input` + `change`（`bubbles: true`）。
4. **`press(locator, key)`**：聚焦后派发 `keydown` →（`Enter` 单行表单隐式提交 / `Space` 激活）→ `keyup`。

### 4.3 Action Settlement（动作收敛策略）

1. 立即排空当前全部 Microtask（Promise + `MutationObserver`）；
2. 若触发顶层导航：等待新页面按 `wait_until`（`domcontentloaded` / `load` / `networkidle`）收敛；
3. 若停留在同页（SPA 交互）：进入短窗观察（默认 `settle_quiet_ms = 120 ms`，总上限 `timeout_ms = 5000 ms`），追踪本次动作触发的飞行中 `fetch`/XHR 与短定时器（`<= 500 ms`），请求归零且 DOM 连续安静 `settle_quiet_ms` 后立即返回结果与可选 **APIR Delta**。

---

## 5. Tier-2 完整浏览器升级协议（Browser Escalation Protocol）

当遇到超出 1–3 MB 无渲染运行时合理职责范围的网页时，WebR 立即返回结构化升级信号与 Handoff Bundle，由宿主或 AIOS 平滑路由至 Chromium Headless / CDP。

### 5.1 标准化升级原因码（`webr_escalation_reason_t`）

| 原因码 | 触发条件 | 建议宿主动作 |
| :--- | :--- | :--- |
| `WEBR_ESC_CHALLENGE` | 检测到人机验证或反自动化挑战页（HTTP 403/429/503 + Cloudflare Turnstile / reCAPTCHA / hCaptcha / Altcha / PoW 特征） | 交由可见真实浏览器或人工完成验证（**WebR 绝不尝试破解或绕过**） |
| `WEBR_ESC_CANVAS_UI` | 页面主体交互区域依赖全屏 `<canvas>` / WebGL / WebGPU | 升级至具备视觉渲染与坐标点击的真实浏览器 |
| `WEBR_ESC_AUTH_POPUP` | 页面调用 `window.open()` 触发第三方 OAuth/SSO 弹窗登录、WebAuthn/Passkey (`navigator.credentials`) | 升级至真实浏览器完成交互式认证后回灌登录态 |
| `WEBR_ESC_MISSING_API` | 页面核心启动阶段命中未实现的 P3 API（如强依赖 `IndexedDB`/`ServiceWorker`/`SubtleCrypto`）并导致页面无法渲染有效内容 | 升级至真实浏览器并记录 API 缺口遥测 |
| `WEBR_ESC_JS_CRASH` | 页面主脚本发生连续致命异常或超出内存/CPU 熔断限额且页面无有效内容 | 升级至真实浏览器或上报故障 |

### 5.2 双向状态交接包（Handoff Bundle）

```json
{
  "handoff_version": "1.0",
  "reason": "WEBR_ESC_AUTH_POPUP",
  "detail": "Script invoked window.open('https://accounts.example.com/oauth/authorize?...')",
  "url": "https://app.example.com/login",
  "method": "GET",
  "cookies": [
    { "name": "sid", "value": "<redacted_or_included_by_policy>", "domain": ".example.com", "path": "/", "secure": true, "httpOnly": true, "sameSite": "Lax", "expires": 1800000000 }
  ],
  "origins": [
    {
      "origin": "https://app.example.com",
      "localStorage": { "theme": "dark" },
      "sessionStorage": { "pkce_verifier": "..." }
    }
  ],
  "pending_action": { "op": "click", "locator": { "role": "button", "name": "Sign in with SSO" } }
}
```

**逆向回灌（State Re-Hydration）**：完整浏览器完成登录或人工验证后，宿主或 AIOS 通过 `webr_session_import_state()` 将最新 Cookie 与 `localStorage` 回灌回 WebR Session，后续常规任务回归轻量快速的 WebR 执行。
