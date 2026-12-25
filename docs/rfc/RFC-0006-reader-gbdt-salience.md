# RFC-0006：面向 WebR 的微型量化 GBDT 正文提取与显著性裁剪引擎

- **RFC 编号**：0006
- **标题**：Micro Quantized Window-Aware GBDT Reader & Salience Pruner (`webr_gbdt` / `webr_reader`)
- **状态**：Draft v1.0（已进入原型实施）
- **参考启发**：`taehnkim/webxtract`（流式分块 + 微型量化 GBDT 森林架构）
- **关联文档**：[RFC-0001](./RFC-0001-core-architecture.md) · [RFC-0002](./RFC-0002-dom-js-eventloop.md) · [RFC-0003](./RFC-0003-semantic-apir-action.md)

---

## 1. 动机：为什么规则式 `mode: "reader"` 不够用？

在 RFC-0003 中，`mode: "reader"` 依靠 HTML5 语义标签（`<main>`、`<article>`、`<nav>`、`<footer>`、`<aside>`）裁剪噪声。这在语义规范的现代文档站表现良好，但在真实互联网上大量新闻门户、中文资讯站、博客与论坛中存在严重的 **`<div>` 汤（Div Soup）** 现象：
- 正文、侧边栏热门榜单、相关推荐卡片、订阅弹窗、版权声明和评论区全部嵌套在无语义 `<div>` 中；
- 仅凭标签名无法区分核心正文块与高链接密度噪声块；
- 若退化为把整页全部丢给 LLM，Token 浪费高达 **3x–10x** 且极易混入间接提示词注入噪声。

`webxtract` 证明了一个极具启发性的方向：**无需 LLM、无需重型规则库，仅用 ~30 KB 级量化 GBDT（梯度提升决策树）森林，对相邻块窗口上下文（Window-Aware Context）打分，即可在数毫秒内高精度提取正文、标题、作者与发布日期。**

而 **WebR 具备比静态 HTML 提取器更高的上限**：WebR 先完成 Tier 1 SPA 渲染/Hydration 与 7 属性 Min-Style 可见性裁剪（彻底剔除 `display:none`/`[hidden]`/`aria-hidden`），再在干净的可见 DOM 块上运行纯 C11 定点量化 GBDT，同时零外部依赖、代码+权重体积仅 **~6–35 KB**。

---

## 2. 二进制量化森林格式（`WBRM` v1 / `.webrm`）

为彻底消除浮点运算差异、压缩 `.rodata` 体积并支持运行期热替换自定义训练模型，WebR 定义紧凑的定点量化森林格式 `WBRM` v1：

### 2.1 数据结构（纯整数定点数，×1000 缩放）

```c
#define WEBR_GBDT_MAGIC       0x4D524257u /* "WBRM" little-endian */
#define WEBR_GBDT_VERSION     1u
#define WEBR_GBDT_NODE_LEAF   (1u << 0)

/* 8-byte compact tree node: 16 trees x 15 nodes = 1,920 bytes! */
typedef struct webr_gbdt_node {
    uint8_t  feature_idx;  /* 0..255 (内部节点特征下标) */
    uint8_t  flags;        /* bit0: WEBR_GBDT_NODE_LEAF */
    int16_t  threshold;    /* 内部节点阈值 (int16 定点) 或叶节点 logit 权重 (x1000) */
    uint16_t left_idx;     /* feature <= threshold 跳转下标 (树内相对偏移) */
    uint16_t right_idx;    /* feature >  threshold 跳转下标 (树内相对偏移) */
} webr_gbdt_node_t;
```

- **单次推理复杂度**：$O(\text{num\_trees} \times \text{max\_depth})$，无动态内存分配、无浮点除法，16 棵深度 3–4 的树处理 200 个正文块耗时 **< 0.3 ms**；
- **内置默认权重 + 运行期外挂**：默认在 `webr_reader.c` 中内置校准后的基础森林（~3 KB `.rodata`），同时提供 `webr_gbdt_load_buffer()` 加载由 `scripts/train_reader_gbdt.py` 在自有语料上训练导出的 `.webrm` 权重文件。

---

## 3. 24 维窗口感知块特征体系（Window-Aware Block Features）

遍历 Canonical Live DOM（已通过 `webr_style_is_subtree_pruned()` 过滤不可见节点）抽取原子语义块（`p`、`h1..h6`、`li`、`blockquote`、`pre`、`td`、`figcaption` 及直接包含文本的叶子 `div`/`section`），为每个块计算 **16 维自身特征 + 8 维前后滑窗上下文特征**：

| 索引 | 特征名 | 缩放 / 含义 |
| :---: | :--- | :--- |
| 0 | `text_chars` | 可见规范化字符数（CJK 按 2 倍信息密度等效加权，clamp 32767） |
| 1 | `word_count` | 词/CJK 字符组计数 |
| 2 | `link_density` | 链接内字符占比 × 1000（`0..1000`，高值强烈指向导航/相关推荐） |
| 3 | `punct_density` | 句读标点（`.。!！?？,，;；:：`）每百字符密度 × 10 |
| 4 | `dom_depth` | DOM 嵌套深度 |
| 5 | `tag_kind` | 块标签枚举（`p=1, heading=2, quote/pre=3, li=4, div=5, cell=6, chrome=7`） |
| 6 | `in_main` | 是否位于 `<main>` / `[role="main"]` 内（0/1） |
| 7 | `in_article` | 是否位于 `<article>` 内（0/1） |
| 8 | `in_chrome` | 是否位于 `<nav>` / `<footer>` / `<aside>` / `<header>` / `[role="navigation"|"banner"|"contentinfo"|"complementary"]` 内（0/1） |
| 9 | `pos_class_score` | 自身及祖先 `class`/`id` 命中正向词根（`article`/`content`/`post`/`story`/`prose`/`markdown`/`entry`/`body`）加权分 |
| 10 | `neg_class_score` | 自身及祖先 `class`/`id` 命中负向词根（`nav`/`menu`/`sidebar`/`footer`/`ad-`/`promo`/`related`/`recommend`/`comment`/`share`/`cookie`/`subscribe`/`popup`/`widget`/`toolbar`/`breadcrumb`）加权分 |
| 11 | `is_heading` | 是否为 `h1..h6`（0/1） |
| 12 | `is_code_or_quote` | 是否为 `<pre>`/`<code>`/`<blockquote>`（0/1） |
| 13 | `rel_doc_pos` | 块在文档中的相对位置 × 1000（`0..1000`） |
| 14 | `interactive_cnt` | 块内表单/按钮交互控件数量 |
| 15 | `digit_ratio` | 数字字符占比 × 1000（识别纯时间/价格/统计列表） |
| **16–19** | **`prev_{text_chars, link_density, neg_score, same_parent}`** | **前一个可见块的窗口上下文特征** |
| **20–23** | **`next_{text_chars, link_density, neg_score, same_parent}`** | **后一个可见块的窗口上下文特征** |

> **关键设计（中英双语适配）**：中文/日文文本无空格分词，若仅按空格统计 `word_count` 会误杀中文正文。本特征提取器对 UTF-8 多字节 CJK 字符按等效词密度计权，确保中文新闻/技术文章与英文文章获得一致的正文高分！

---

## 4. 元数据排序器与门控机制

借鉴 `webxtract` 的多专家分工思路，除正文块分类器外，同步内置 4 个轻量提取器：
1. **Page Classifier**：基于保留正文总字数、高分正文块数与链接块占比，将页面分类为 `"article"` / `"listing"` / `"app"` / `"other"`；
2. **Title Ranker**：在 `JSON-LD headline`、`og:title`、`<h1>`（非站标 Logo）、`<title>`（自动剥离 ` | SiteName` / ` - SiteName` 尾缀）之间打分选优；
3. **Author Presence Gate + Ranker**：先由门控检查结构化线索（`JSON-LD author`、`<meta name="author">`、`rel="author"`、`[itemprop="author"]`、显著 `byline` 类），未过门控时返回空列表，彻底杜绝把“编辑推荐”“登录”误判为作者；
4. **Published Date Selector**：按置信度依次提取 `JSON-LD datePublished`、`<meta property="article:published_time">`、`<time datetime="...">` 并规范化 ISO-8601 日期前缀。

---

## 5. 与 WebR APIR `mode: "reader"` 及显著性裁剪的融合

- **`mode: "reader"` 增强**：
  - 对每个可见块计算 `logit = webr_gbdt_predict(&forest, feats)`，保留 `logit > threshold` 的正文块，以及紧邻保留正文之前的章节标题（`h1..h6`）；
  - 在 APIR JSON 中输出精炼后的 `nodes`（大幅削减侧边栏/推荐/页脚噪声）及新增结构化 `reader` 字段：
    ```json
    "reader": {
      "page_type": "article",
      "title": "Micro Web Runtime Architecture",
      "authors": ["Alice Chen"],
      "published_at": "2026-12-24",
      "word_count": 642,
      "kept_blocks": 14,
      "pruned_blocks": 29,
      "body_markdown": "# Micro Web Runtime Architecture\n\n..."
    }
    ```
- **预算感知显著性裁剪（Salience Pruning）**：当 `max_nodes` / `max_text_chars` 预算不足时，可调用 `webr_reader_score_block()` 优先保留高显著性正文块与主交互控件，而不是粗暴按源码尾部截断。

---

## 6. 体积与性能预算

| 指标 | 预算 |
| :--- | :--- |
| `webr_gbdt.c` + `webr_reader.c` 代码体积（`-Os`） | **≤ 12 KB** `.text` |
| 内置默认量化森林权重（`.rodata`） | **≤ 4 KB**（支持外挂 ≤ 32 KB `.webrm`） |
| 推理延迟（200 块文档，Linux x86_64） | **< 1.5 ms** |
| 外部依赖 | **0**（纯 C11，零浮点核心循环） |
