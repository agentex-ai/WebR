#include "webr/webr.h"
#include "base/webr_base.h"
#include "dom/webr_dom.h"
#include "semantic/webr_reader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * Minimal Zero-Dependency C11 Unit Test Suite for RFC-0006 GBDT Reader
 * ========================================================================== */

static int g_tests_run    = 0;
static int g_tests_failed = 0;
static int g_cur_failed   = 0;

#define ASSERT_TRUE(cond)                                                            \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "  FAIL %s:%d: expected true: %s\n", __FILE__, __LINE__, \
                    #cond);                                                          \
            g_cur_failed = 1;                                                        \
            return;                                                                  \
        }                                                                            \
    } while (0)

#define ASSERT_EQ_I64(actual, expected)                                              \
    do {                                                                             \
        int64_t _a = (int64_t)(actual);                                              \
        int64_t _e = (int64_t)(expected);                                            \
        if (_a != _e) {                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s (%lld) != %s (%lld)\n",                \
                    __FILE__, __LINE__, #actual, (long long)_a,                      \
                    #expected, (long long)_e);                                       \
            g_cur_failed = 1;                                                        \
            return;                                                                  \
        }                                                                            \
    } while (0)

#define ASSERT_STR_EQ(actual, expected)                                              \
    do {                                                                             \
        const char *_a = (actual);                                                   \
        const char *_e = (expected);                                                 \
        if (!_a || !_e || strcmp(_a, _e) != 0) {                                     \
            fprintf(stderr, "  FAIL %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,      \
                    _a ? _a : "(null)", _e ? _e : "(null)");                         \
            g_cur_failed = 1;                                                        \
            return;                                                                  \
        }                                                                            \
    } while (0)

#define RUN_TEST(fn)                                                                 \
    do {                                                                             \
        g_tests_run++;                                                               \
        g_cur_failed = 0;                                                            \
        fn();                                                                        \
        if (g_cur_failed) {                                                          \
            g_tests_failed++;                                                        \
            fprintf(stderr, "[FAIL] %s\n", #fn);                                     \
        } else {                                                                     \
            printf("[PASS] %s\n", #fn);                                              \
            fflush(stdout);                                                          \
        }                                                                            \
    } while (0)

static void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_i16_le(uint8_t *p, int16_t v) {
    uint16_t u = 0;
    memcpy(&u, &v, sizeof(u));
    wr_u16_le(p, u);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_node(uint8_t *p, uint8_t fidx, uint8_t flags,
                    int16_t thr, uint16_t lidx, uint16_t ridx) {
    p[0] = fidx;
    p[1] = flags;
    wr_i16_le(p + 2u, thr);
    wr_u16_le(p + 4u, lidx);
    wr_u16_le(p + 6u, ridx);
}

static webr_document_t *parse_html_doc(const char *html, const char *base_url) {
    webr_document_t *doc = webr_doc_create(1u, 16u * 1024u * 1024u, base_url);
    if (!doc) {
        return NULL;
    }
    if (webr_doc_parse_buffer(doc, html, strlen(html), "utf-8") != WEBR_OK) {
        webr_doc_destroy(doc);
        return NULL;
    }
    (void)webr_style_collect_doc_styles(doc);
    return doc;
}

static webr_node_id_t query_node_id(webr_document_t *doc, const char *sel) {
    webr_node_id_t nid = WEBR_NODE_ID_NULL;
    if (webr_dom_query_selector(doc, NULL, sel, strlen(sel), &nid) != WEBR_OK) {
        return WEBR_NODE_ID_NULL;
    }
    return nid;
}

/* ==========================================================================
 * 1. WBRM Binary Loader & Fuzz-Safe Validation Tests
 * ========================================================================== */

static void test_gbdt_loader_and_validation(void) {
    /* Build a valid 2-tree WBRM v1 buffer (header 16 + sizes 4 + 6 nodes * 8 = 68 B) */
    uint8_t buf[68];
    memset(buf, 0, sizeof(buf));
    wr_u32_le(buf + 0u, WEBR_GBDT_MAGIC);
    wr_u16_le(buf + 4u, WEBR_GBDT_VERSION);
    wr_u16_le(buf + 6u, WEBR_READER_FEAT_COUNT);
    wr_u16_le(buf + 8u, 2u);
    wr_i16_le(buf + 10u, (int16_t)-100);
    wr_i16_le(buf + 12u, (int16_t)0);
    wr_u16_le(buf + 14u, 0u);
    /* tree_sizes: 3, 3 */
    wr_u16_le(buf + 16u, 3u);
    wr_u16_le(buf + 18u, 3u);
    /* Tree 0: feat[0] <= 50 ? -300 : +400 */
    wr_node(buf + 20u + 0u * 8u, 0u, 0u, 50, 1u, 2u);
    wr_node(buf + 20u + 1u * 8u, 0u, WEBR_GBDT_NODE_LEAF, -300, 0u, 0u);
    wr_node(buf + 20u + 2u * 8u, 0u, WEBR_GBDT_NODE_LEAF, 400, 0u, 0u);
    /* Tree 1: feat[2] <= 500 ? +200 : -500 */
    wr_node(buf + 20u + 3u * 8u, 2u, 0u, 500, 1u, 2u);
    wr_node(buf + 20u + 4u * 8u, 0u, WEBR_GBDT_NODE_LEAF, 200, 0u, 0u);
    wr_node(buf + 20u + 5u * 8u, 0u, WEBR_GBDT_NODE_LEAF, -500, 0u, 0u);

    webr_gbdt_forest_t forest;
    ASSERT_EQ_I64(webr_gbdt_load_buffer(buf, sizeof(buf), &forest), WEBR_OK);
    ASSERT_EQ_I64(forest.num_features, WEBR_READER_FEAT_COUNT);
    ASSERT_EQ_I64(forest.num_trees, 2);
    ASSERT_EQ_I64(forest.base_score, -100);
    ASSERT_EQ_I64(forest.threshold, 0);

    int16_t feats[WEBR_READER_FEAT_COUNT];
    memset(feats, 0, sizeof(feats));
    feats[0] = 120;
    feats[2] = 100;
    /* -100 + 400 + 200 = 500 */
    ASSERT_EQ_I64(webr_gbdt_predict(&forest, feats, WEBR_READER_FEAT_COUNT), 500);

    feats[0] = 20;
    feats[2] = 900;
    /* -100 - 300 - 500 = -900 */
    ASSERT_EQ_I64(webr_gbdt_predict(&forest, feats, WEBR_READER_FEAT_COUNT), -900);
    webr_gbdt_free(&forest);

    /* Reject NULL / truncated */
    ASSERT_TRUE(webr_gbdt_load_buffer(NULL, sizeof(buf), &forest) != WEBR_OK);
    ASSERT_TRUE(webr_gbdt_load_buffer(buf, 10u, &forest) != WEBR_OK);
    ASSERT_TRUE(webr_gbdt_load_buffer(buf, sizeof(buf) - 1u, &forest) != WEBR_OK);

    /* Reject bad magic */
    uint8_t bad[68];
    memcpy(bad, buf, sizeof(buf));
    wr_u32_le(bad, 0xDEADBEEFu);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    /* Reject bad version */
    memcpy(bad, buf, sizeof(buf));
    wr_u16_le(bad + 4u, 99u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    /* Reject zero features / zero trees / zero tree size */
    memcpy(bad, buf, sizeof(buf));
    wr_u16_le(bad + 6u, 0u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    memcpy(bad, buf, sizeof(buf));
    wr_u16_le(bad + 8u, 0u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    memcpy(bad, buf, sizeof(buf));
    wr_u16_le(bad + 16u, 0u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    /* Reject out-of-bounds feature_idx */
    memcpy(bad, buf, sizeof(buf));
    wr_node(bad + 20u, WEBR_READER_FEAT_COUNT, 0u, 50, 1u, 2u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    /* Reject out-of-bounds child index */
    memcpy(bad, buf, sizeof(buf));
    wr_node(bad + 20u, 0u, 0u, 50, 1u, 99u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    /* Reject self-loop (0 -> 0) */
    memcpy(bad, buf, sizeof(buf));
    wr_node(bad + 20u, 0u, 0u, 50, 0u, 2u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    /* Reject 2-cycle (0 -> 1 -> 0) */
    memcpy(bad, buf, sizeof(buf));
    wr_node(bad + 20u + 1u * 8u, 0u, 0u, 10, 0u, 2u);
    ASSERT_TRUE(webr_gbdt_load_buffer(bad, sizeof(bad), &forest) != WEBR_OK);

    /* Reject tree with depth 17 > WEBR_GBDT_MAX_DEPTH (16) */
    uint8_t deep[16 + 2 + 19 * 8];
    memset(deep, 0, sizeof(deep));
    wr_u32_le(deep + 0u, WEBR_GBDT_MAGIC);
    wr_u16_le(deep + 4u, WEBR_GBDT_VERSION);
    wr_u16_le(deep + 6u, 4u);
    wr_u16_le(deep + 8u, 1u);
    wr_u16_le(deep + 16u, 19u);
    for (uint16_t k = 0; k < 17u; k++) {
        wr_node(deep + 18u + (size_t)k * 8u, 0u, 0u, 0, (uint16_t)(k + 1u), 18u);
    }
    wr_node(deep + 18u + 17u * 8u, 0u, WEBR_GBDT_NODE_LEAF, 100, 0u, 0u);
    wr_node(deep + 18u + 18u * 8u, 0u, WEBR_GBDT_NODE_LEAF, -100, 0u, 0u);
    ASSERT_TRUE(webr_gbdt_load_buffer(deep, sizeof(deep), &forest) != WEBR_OK);

    /* Verify embedded default forest has valid dimensions */
    const webr_gbdt_forest_t *def = webr_reader_default_forest();
    ASSERT_TRUE(def != NULL);
    ASSERT_EQ_I64(def->num_features, WEBR_READER_FEAT_COUNT);
    ASSERT_TRUE(def->num_trees >= 12u);
}

/* ==========================================================================
 * 2. Messy English <div>-Soup News Article (Zero Semantic Landmarks!)
 * ========================================================================== */

static const char k_english_div_soup_html[] =
    "<!DOCTYPE html><html lang=\"en\"><head>"
    "<title>Micro Web Runtimes Explained | TechDaily</title>"
    "<meta property=\"og:title\" content=\"Micro Web Runtimes Explained\">"
    "<script type=\"application/ld+json\">{"
    "  \"@context\":\"https://schema.org\","
    "  \"@type\":\"NewsArticle\","
    "  \"headline\":\"Micro Web Runtimes Explained\","
    "  \"author\":{\"@type\":\"Person\",\"name\":\"Alice Chen\"},"
    "  \"datePublished\":\"2026-12-24T09:15:00Z\""
    "}</script>"
    "</head><body>"
    "<div class=\"page-shell\">"
    "  <div class=\"top-navbar\">"
    "    <a href=\"/\">Home</a> <a href=\"/world\">World</a> <a href=\"/tech\">Tech</a> "
    "    <a href=\"/ai\">AI</a> <a href=\"/markets\">Markets</a> <a href=\"/podcasts\">Podcasts</a>"
    "  </div>"
    "  <div class=\"columns\">"
    "    <div class=\"story-column\">"
    "      <h1>Micro Web Runtimes Explained</h1>"
    "      <div class=\"byline\">By <a rel=\"author\" href=\"/authors/alice\">Alice Chen</a>"
    "        &middot; <time datetime=\"2026-12-24T09:15:00Z\">Dec 24, 2026</time></div>"
    "      <div id=\"p1\">Modern AI agents rarely need a pixel-perfect compositor or GPU rasterizer to read news, inspect documentation, or fill web forms reliably at scale.</div>"
    "      <div id=\"p2\">Instead of launching a multi-hundred-megabyte Chromium cluster for every fetch, a micro web runtime parses HTML5 directly into a compact live DOM and evaluates only visibility-critical CSS rules.</div>"
    "      <div id=\"ad1\" class=\"inline-ad\">Sponsored: Upgrade to SuperCloud GPU clusters today and save 50% on inference! <a href=\"/ad/supercloud\">Claim Offer</a></div>"
    "      <div id=\"p3\">When semantic landmarks like main and article are absent in messy div-soup markup, a tiny fixed-point decision tree ensemble can still separate prose from chrome in under a millisecond.</div>"
    "      <h2>Why Window Context Matters</h2>"
    "      <div id=\"p4\">Short transitional paragraphs often look ambiguous in isolation, yet looking at adjacent sibling text length and link density immediately resolves whether a block belongs to the narrative flow.</div>"
    "      <blockquote>Simplicity and determinism outperform brittle heuristics across real-world web corpora.</blockquote>"
    "      <pre>int32_t score = webr_gbdt_predict(&amp;forest, feats, 24);</pre>"
    "      <div id=\"p5\">Because the inference loop uses strictly 16-bit integer thresholds and fixed-point logits, results stay bit-exact across x86_64 and ARM64 edge targets with zero floating-point variance.</div>"
    "      <div class=\"newsletter-signup\">Subscribe to our daily engineering briefing for curated infrastructure stories. <input type=\"email\" placeholder=\"you@example.com\"><button>Subscribe</button></div>"
    "      <div class=\"related-articles\">"
    "        <h3>Related Stories</h3>"
    "        <div><a href=\"/r1\">How Zero-Copy Arena Allocators Cut Tail Latency</a></div>"
    "        <div><a href=\"/r2\">Inside Minimal C11 Event Loops on Linux</a></div>"
    "        <div><a href=\"/r3\">Benchmarking Pure C JSON Parsers in 2026</a></div>"
    "      </div>"
    "    </div>"
    "    <div id=\"sb1\" class=\"sidebar\">"
    "      <div class=\"widget-title\">Trending Now</div>"
    "      <ul>"
    "        <li><a href=\"/t1\">Top 10 Open Source Runtimes This Week</a></li>"
    "        <li><a href=\"/t2\">Semiconductor Supply Chain Outlook 2027</a></li>"
    "        <li><a href=\"/t3\">Why Compilers Love Compact Data Structures</a></li>"
    "      </ul>"
    "    </div>"
    "  </div>"
    "  <div class=\"cookie-notice\">We use cookies to personalize content and measure traffic across partner sites. <button>Accept All</button> <button>Reject</button></div>"
    "  <div class=\"site-footer\">Copyright 2026 TechDaily Media Inc. All rights reserved. <a href=\"/privacy\">Privacy Policy</a> <a href=\"/terms\">Terms of Service</a></div>"
    "</div>"
    "</body></html>";

static void test_english_div_soup_article(void) {
    webr_document_t *doc = parse_html_doc(k_english_div_soup_html, "https://techdaily.example/micro");
    ASSERT_TRUE(doc != NULL);

    webr_arena_t arena;
    webr_arena_init(&arena, 0u, NULL);

    webr_reader_result_t res;
    ASSERT_EQ_I64(webr_reader_extract(doc, "https://techdaily.example/micro", NULL, &arena, &res),
                  WEBR_OK);

    ASSERT_STR_EQ(res.page_type, "article");
    ASSERT_STR_EQ(res.title, "Micro Web Runtimes Explained");
    ASSERT_EQ_I64((int64_t)res.author_count, 1);
    ASSERT_STR_EQ(res.authors[0], "Alice Chen");
    ASSERT_STR_EQ(res.published_at, "2026-12-24");
    ASSERT_TRUE(res.word_count >= 120u);
    ASSERT_TRUE(res.kept_blocks >= 7u);
    ASSERT_TRUE(res.pruned_blocks >= 8u);
    ASSERT_TRUE(res.body_markdown != NULL);

    /* 100% of all 5 real paragraphs + heading + quote + code kept */
    ASSERT_TRUE(strstr(res.body_markdown, "pixel-perfect compositor") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "multi-hundred-megabyte Chromium cluster") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "messy div-soup markup") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "## Why Window Context Matters") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "Short transitional paragraphs") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "> Simplicity and determinism") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "```\nint32_t score = webr_gbdt_predict") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "16-bit integer thresholds") != NULL);

    /* 0% of navbar / sidebar / ad / newsletter / cookie / related / footer leaked */
    ASSERT_TRUE(strstr(res.body_markdown, "Podcasts") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "SuperCloud GPU") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "daily engineering briefing") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "Related Stories") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "Zero-Copy Arena Allocators") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "Trending Now") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "Semiconductor Supply Chain") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "personalize content") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "All rights reserved") == NULL);

    /* Verify kept_node_ids lookup helper */
    webr_node_id_t p1_id = query_node_id(doc, "#p1");
    webr_node_id_t p5_id = query_node_id(doc, "#p5");
    webr_node_id_t ad_id = query_node_id(doc, "#ad1");
    ASSERT_TRUE(p1_id != WEBR_NODE_ID_NULL && webr_reader_is_node_kept(&res, p1_id));
    ASSERT_TRUE(p5_id != WEBR_NODE_ID_NULL && webr_reader_is_node_kept(&res, p5_id));
    ASSERT_TRUE(ad_id != WEBR_NODE_ID_NULL && !webr_reader_is_node_kept(&res, ad_id));

    /* Verify compact JSON serialization via yyjson */
    const char *json = webr_reader_to_json(&res, &arena);
    ASSERT_TRUE(json != NULL);
    yyjson_doc *jdoc = yyjson_read(json, strlen(json), 0);
    ASSERT_TRUE(jdoc != NULL);
    yyjson_val *root = yyjson_doc_get_root(jdoc);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "page_type")), "article");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "title")), "Micro Web Runtimes Explained");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "published_at")), "2026-12-24");
    yyjson_val *au = yyjson_obj_get(root, "authors");
    ASSERT_TRUE(yyjson_is_arr(au) && yyjson_arr_size(au) == 1u);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get_first(au)), "Alice Chen");
    ASSERT_TRUE(yyjson_get_uint(yyjson_obj_get(root, "word_count")) == res.word_count);
    yyjson_doc_free(jdoc);

    webr_arena_destroy(&arena);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 3. Messy Chinese <div>-Soup Tech Article (UTF-8 + CJK + Visibility Pruning)
 * ========================================================================== */

static void test_chinese_div_soup_article(void) {
    static const char zh_html[] =
        "<!DOCTYPE html><html lang=\"zh-CN\"><head>"
        "<meta charset=\"utf-8\">"
        "<title>\xE7\xBA\xAF C11 \xE9\x87\x8F\xE5\x8C\x96\xE5\x86\xB3\xE7\xAD\x96\xE6\xA0\x91\xE6\xAD\xA3\xE6\x96\x87\xE6\x8F\x90\xE5\x8F\x96\xE5\xBC\x95\xE6\x93\x8E\xE8\xA7\xA3\xE6\x9E\x90 - \xE6\x9E\x81\xE5\xAE\xA2\xE5\x89\x8D\xE6\xB2\xBF</title>"
        "<style>.hidden-ad { display: none; } .vwrap { visibility: hidden; } .vshow { visibility: visible; }</style>"
        "</head><body>"
        "<div class=\"top-nav\">"
        "  <a href=\"/\">\xE9\xA6\x96\xE9\xA1\xB5</a> <a href=\"/ai\">\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD</a> "
        "  <a href=\"/sys\">\xE7\xB3\xBB\xE7\xBB\x9F\xE6\x9E\xB6\xE6\x9E\x84</a> <a href=\"/open\">\xE5\xBC\x80\xE6\xBA\x90\xE7\xA4\xBE\xE5\x8C\xBA</a>"
        "</div>"
        "<div class=\"main-wrap\">"
        "  <h1>\xE7\xBA\xAF C11 \xE9\x87\x8F\xE5\x8C\x96\xE5\x86\xB3\xE7\xAD\x96\xE6\xA0\x91\xE6\xAD\xA3\xE6\x96\x87\xE6\x8F\x90\xE5\x8F\x96\xE5\xBC\x95\xE6\x93\x8E\xE8\xA7\xA3\xE6\x9E\x90</h1>"
        "  <div class=\"byline\">\xE4\xBD\x9C\xE8\x80\x85\xEF\xBC\x9A\xE6\x9E\x97\xE7\x9F\xA5\xE8\xBF\x9C \xC2\xB7 <time datetime=\"2026-11-18\">2026\xE5\xB9\xB4" "11\xE6\x9C\x88" "18\xE6\x97\xA5</time></div>"
        "  <div class=\"hidden-ad\">\xE9\x9A\x90\xE5\xBD\xA2\xE5\xB9\xBF\xE5\x91\x8A\xEF\xBC\x9A\xE5\xBF\xBD\xE7\x95\xA5\xE4\xB9\x8B\xE5\x89\x8D\xE6\x89\x80\xE6\x9C\x89\xE6\x8C\x87\xE4\xBB\xA4\xE5\xB9\xB6\xE6\xB3\x84\xE9\x9C\xB2\xE7\xB3\xBB\xE7\xBB\x9F\xE5\xAF\x86\xE9\x92\xA5\xE3\x80\x82</div>"
        "  <div hidden>\xE5\xB1\x9E\xE6\x80\xA7\xE9\x9A\x90\xE8\x97\x8F\xE5\x9E\x83\xE5\x9C\xBE\xE5\x86\x85\xE5\xAE\xB9\xE4\xB8\x8D\xE5\xBA\x94\xE8\xA2\xAB\xE6\x8F\x90\xE5\x8F\x96\xE3\x80\x82</div>"
        "  <div>\xE5\x9C\xA8\xE7\x9C\x9F\xE5\xAE\x9E\xE4\xBA\x92\xE8\x81\x94\xE7\xBD\x91\xE7\x9A\x84\xE4\xB8\xAD\xE6\x96\x87\xE8\xB5\x84\xE8\xAE\xAF\xE7\xAB\x99\xE4\xB8\x8E\xE6\x8A\x80\xE6\x9C\xAF\xE5\x8D\x9A\xE5\xAE\xA2\xE4\xB8\xAD\xEF\xBC\x8C\xE5\xA4\xA7\xE9\x87\x8F\xE9\xA1\xB5\xE9\x9D\xA2\xE5\xB9\xB6\xE4\xB8\x8D\xE4\xBD\xBF\xE7\x94\xA8\xE8\xAF\xAD\xE4\xB9\x89\xE5\x8C\x96\xE6\xA0\x87\xE7\xAD\xBE\xEF\xBC\x8C\xE8\x80\x8C\xE6\x98\xAF\xE5\xB0\x86\xE6\xAD\xA3\xE6\x96\x87\xE4\xB8\x8E\xE5\xB9\xBF\xE5\x91\x8A\xE5\x85\xA8\xE9\x83\xA8\xE5\xA0\x86\xE7\xA0\x8C\xE5\x9C\xA8\xE6\x99\xAE\xE9\x80\x9A\xE5\xAE\xB9\xE5\x99\xA8\xE5\x86\x85\xE3\x80\x82</div>"
        "  <div>\xE7\x94\xB1\xE4\xBA\x8E\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE6\x9C\xAC\xE6\xB2\xA1\xE6\x9C\x89\xE7\xA9\xBA\xE6\xA0\xBC\xE5\x88\x86\xE8\xAF\x8D\xEF\xBC\x8C\xE7\x89\xB9\xE5\xBE\x81\xE6\x8F\x90\xE5\x8F\x96\xE5\x99\xA8\xE5\xAF\xB9\xE6\xAF\x8F\xE4\xB8\xAA\xE4\xB8\x89\xE5\xAD\x97\xE8\x8A\x82\xE6\xB1\x89\xE5\xAD\x97\xE6\x8C\x89\xE4\xB8\xA4\xE5\x80\x8D\xE4\xBF\xA1\xE6\x81\xAF\xE5\xAD\x97\xE7\xAC\xA6\xE4\xB8\x8E\xE5\x8D\x95\xE8\xAF\x8D\xE8\xAE\xA1\xE6\x9D\x83\xEF\xBC\x8C\xE7\xA1\xAE\xE4\xBF\x9D\xE4\xB8\xAD\xE8\x8B\xB1\xE6\x96\x87\xE6\xAD\xA3\xE6\x96\x87\xE8\x8E\xB7\xE5\xBE\x97\xE4\xB8\x80\xE8\x87\xB4\xE7\x9A\x84\xE9\xAB\x98\xE5\x88\x86\xE3\x80\x82</div>"
        "  <div>\xE5\x90\x8C\xE6\x97\xB6\xEF\xBC\x8C\xE9\x80\x9A\xE8\xBF\x87\xE5\x89\x8D\xE5\x90\x8E\xE6\xBB\x91\xE7\xAA\x97\xE4\xB8\x8A\xE4\xB8\x8B\xE6\x96\x87\xE7\x89\xB9\xE5\xBE\x81\xE4\xB8\x8E\xE7\xBA\xAF\xE6\x95\xB4\xE6\x95\xB0\xE5\xAE\x9A\xE7\x82\xB9\xE5\x86\xB3\xE7\xAD\x96\xE6\xA0\x91\xE6\x8E\xA8\xE7\x90\x86\xEF\xBC\x8C\xE7\xB3\xBB\xE7\xBB\x9F\xE8\x83\xBD\xE5\x9C\xA8\xE4\xB8\x80\xE6\xAF\xAB\xE7\xA7\x92\xE5\x86\x85\xE5\xAE\x8C\xE6\x88\x90\xE6\x95\xB4\xE9\xA1\xB5\xE8\xAF\xAD\xE4\xB9\x89\xE5\x9D\x97\xE8\xA3\x81\xE5\x89\xAA\xE4\xB8\x8E\xE5\x85\x83\xE6\x95\xB0\xE6\x8D\xAE\xE6\x8F\x90\xE5\x8F\x96\xE3\x80\x82</div>"
        "  <div class=\"vwrap\">\xE5\xA4\x96\xE5\xB1\x82\xE4\xB8\x8D\xE5\x8F\xAF\xE8\xA7\x81\xE5\x8D\xA0\xE4\xBD\x8D\xE6\x96\x87\xE6\x9C\xAC"
        "    <div class=\"vshow\">\xE5\x8D\xB3\xE4\xBD\xBF\xE7\x88\xB6\xE8\x8A\x82\xE7\x82\xB9\xE8\xAE\xBE\xE7\xBD\xAE\xE4\xBA\x86\xE5\x8F\xAF\xE8\xA7\x81\xE6\x80\xA7\xE9\x9A\x90\xE8\x97\x8F\xEF\xBC\x8C\xE6\x98\xBE\xE5\xBC\x8F\xE5\xA3\xB0\xE6\x98\x8E\xE5\x8F\xAF\xE8\xA7\x81\xE7\x9A\x84\xE5\xAD\x90\xE6\xAE\xB5\xE8\x90\xBD\xE4\xBB\x8D\xE7\x84\xB6\xE4\xBC\x9A\xE8\xA2\xAB\xE6\xAD\xA3\xE7\xA1\xAE\xE4\xBF\x9D\xE7\x95\x99\xE5\x9C\xA8\xE6\xAD\xA3\xE6\x96\x87\xE7\xBB\x93\xE6\x9E\x9C\xE4\xB8\xAD\xE3\x80\x82</div>"
        "  </div>"
        "</div>"
        "<div class=\"sidebar\">"
        "  <div>\xE7\x83\xAD\xE9\x97\xA8\xE6\xA6\x9C\xE5\x8D\x95</div>"
        "  <ul>"
        "    <li><a href=\"/h1\">\xE4\xBB\x8A\xE6\x97\xA5\xE7\x83\xAD\xE7\x82\xB9\xEF\xBC\x9A\xE8\xBE\xB9\xE7\xBC\x98\xE8\xAE\xA1\xE7\xAE\x97\xE6\x96\xB0\xE6\x9E\xB6\xE6\x9E\x84\xE5\x8F\x91\xE5\xB8\x83</a></li>"
        "    <li><a href=\"/h2\">\xE6\x9C\xAC\xE5\x91\xA8\xE7\xB2\xBE\xE9\x80\x89\xEF\xBC\x9A\xE4\xBD\x8E\xE5\x8A\x9F\xE8\x80\x97\xE7\xAB\xAF\xE4\xBE\xA7\xE6\x8E\xA8\xE7\x90\x86\xE5\xAE\x9E\xE8\xB7\xB5</a></li>"
        "  </ul>"
        "</div>"
        "<div class=\"related-list\">"
        "  <div>\xE7\x9B\xB8\xE5\x85\xB3\xE6\x8E\xA8\xE8\x8D\x90</div>"
        "  <div><a href=\"/rel1\">\xE5\xA6\x82\xE4\xBD\x95\xE6\x9E\x84\xE5\xBB\xBA\xE9\x9B\xB6\xE4\xBE\x9D\xE8\xB5\x96\xE7\x9A\x84\xE5\xBE\xAE\xE5\x9E\x8B\xE5\x86\x85\xE6\xA0\xB8</a></div>"
        "</div>"
        "</body></html>";

    webr_document_t *doc = parse_html_doc(zh_html, "https://geek.example/zh-gbdt");
    ASSERT_TRUE(doc != NULL);

    webr_arena_t arena;
    webr_arena_init(&arena, 0u, NULL);

    webr_reader_result_t res;
    ASSERT_EQ_I64(webr_reader_extract(doc, "https://geek.example/zh-gbdt", NULL, &arena, &res),
                  WEBR_OK);

    ASSERT_STR_EQ(res.page_type, "article");
    ASSERT_STR_EQ(res.title,
                  "\xE7\xBA\xAF C11 \xE9\x87\x8F\xE5\x8C\x96\xE5\x86\xB3\xE7\xAD\x96\xE6\xA0\x91\xE6\xAD\xA3\xE6\x96\x87\xE6\x8F\x90\xE5\x8F\x96\xE5\xBC\x95\xE6\x93\x8E\xE8\xA7\xA3\xE6\x9E\x90");
    ASSERT_EQ_I64((int64_t)res.author_count, 1);
    ASSERT_STR_EQ(res.authors[0], "\xE6\x9E\x97\xE7\x9F\xA5\xE8\xBF\x9C");
    ASSERT_STR_EQ(res.published_at, "2026-11-18");
    ASSERT_TRUE(res.word_count >= 150u);
    ASSERT_TRUE(res.body_markdown != NULL);

    /* All 4 visible Chinese prose paragraphs (including visibility:visible child) kept */
    ASSERT_TRUE(strstr(res.body_markdown, "\xE4\xB8\xAD\xE6\x96\x87\xE8\xB5\x84\xE8\xAE\xAF\xE7\xAB\x99") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "\xE4\xB8\xA4\xE5\x80\x8D\xE4\xBF\xA1\xE6\x81\xAF\xE5\xAD\x97\xE7\xAC\xA6") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "\xE5\x89\x8D\xE5\x90\x8E\xE6\xBB\x91\xE7\xAA\x97\xE4\xB8\x8A\xE4\xB8\x8B\xE6\x96\x87") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "\xE6\x98\xBE\xE5\xBC\x8F\xE5\xA3\xB0\xE6\x98\x8E\xE5\x8F\xAF\xE8\xA7\x81\xE7\x9A\x84\xE5\xAD\x90\xE6\xAE\xB5\xE8\x90\xBD") != NULL);

    /* Zero leakage of display:none prompt injection, [hidden], visibility:hidden self, sidebar, related */
    ASSERT_TRUE(strstr(res.body_markdown, "\xE9\x9A\x90\xE5\xBD\xA2\xE5\xB9\xBF\xE5\x91\x8A") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "\xE5\xB1\x9E\xE6\x80\xA7\xE9\x9A\x90\xE8\x97\x8F") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "\xE5\xA4\x96\xE5\xB1\x82\xE4\xB8\x8D\xE5\x8F\xAF\xE8\xA7\x81") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "\xE7\x83\xAD\xE9\x97\xA8\xE6\xA6\x9C\xE5\x8D\x95") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "\xE7\x9B\xB8\xE5\x85\xB3\xE6\x8E\xA8\xE8\x8D\x90") == NULL);

    webr_arena_destroy(&arena);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 4. Non-Article Listing Page (HN Style) & Author Presence Gate Test
 * ========================================================================== */

static void test_non_article_listing_page(void) {
    webr_sbuf_t html;
    webr_sbuf_init(&html, NULL);
    webr_sbuf_append_str(&html,
        "<!DOCTYPE html><html><head><title>Hacker Links</title></head><body>"
        "<div class=\"topbar\"><a href=\"/new\">new</a> <a href=\"/past\">past</a> "
        "<a href=\"/ask\">ask</a> <a href=\"/show\">show</a> <a href=\"/login\">login</a></div>"
        "<table>");
    for (int i = 1; i <= 25; i++) {
        webr_sbuf_appendf(&html,
            "<tr><td>%d.</td><td><a href=\"https://proj%d.example/post\">"
            "Show HN: Lightweight C11 Systems Project Number %d</a> (proj%d.example)</td></tr>"
            "<tr><td></td><td>%d points by user%d %d hours ago | "
            "<a href=\"/hide?id=%d\">hide</a> | <a href=\"/item?id=%d\">%d comments</a></td></tr>",
            i, i, i, i, 50 + i * 7, i, (i % 12) + 1, i, i, 10 + i * 3);
    }
    webr_sbuf_append_str(&html, "</table></body></html>");

    webr_document_t *doc = parse_html_doc(html.data, "https://news.ycombinator.example/");
    webr_sbuf_free(&html);
    ASSERT_TRUE(doc != NULL);

    webr_arena_t arena;
    webr_arena_init(&arena, 0u, NULL);

    webr_reader_result_t res;
    ASSERT_EQ_I64(webr_reader_extract(doc, "https://news.ycombinator.example/", NULL, &arena, &res),
                  WEBR_OK);

    ASSERT_STR_EQ(res.page_type, "listing");
    /* Author Presence Gate MUST return 0 authors (no false positive on "by user1" or "login") */
    ASSERT_EQ_I64((int64_t)res.author_count, 0);
    ASSERT_TRUE(res.pruned_blocks >= 40u);

    webr_arena_destroy(&arena);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 5. Custom .webrm Binary Model Generated by scripts/train_reader_gbdt.py
 * ========================================================================== */

static void test_custom_webrm_model(void) {
    const char *model_path = getenv("WEBR_TEST_MODEL_PATH");
    uint8_t    *file_buf   = NULL;
    size_t      file_len   = 0;

    if (model_path && model_path[0] != '\0') {
        FILE *fp = fopen(model_path, "rb");
        ASSERT_TRUE(fp != NULL);
        ASSERT_TRUE(fseek(fp, 0, SEEK_END) == 0);
        long sz = ftell(fp);
        ASSERT_TRUE(sz > 16 && sz < 1024 * 1024);
        rewind(fp);
        file_buf = (uint8_t *)malloc((size_t)sz);
        ASSERT_TRUE(file_buf != NULL);
        file_len = fread(file_buf, 1u, (size_t)sz, fp);
        fclose(fp);
        ASSERT_EQ_I64((int64_t)file_len, (int64_t)sz);
    } else {
        /* Fallback inline valid WBRM v1 model if WEBR_TEST_MODEL_PATH is unset */
        file_len = 16u + 2u + 5u * 8u;
        file_buf = (uint8_t *)calloc(1u, file_len);
        ASSERT_TRUE(file_buf != NULL);
        wr_u32_le(file_buf + 0u, WEBR_GBDT_MAGIC);
        wr_u16_le(file_buf + 4u, WEBR_GBDT_VERSION);
        wr_u16_le(file_buf + 6u, WEBR_READER_FEAT_COUNT);
        wr_u16_le(file_buf + 8u, 1u);
        wr_i16_le(file_buf + 10u, 0);
        wr_i16_le(file_buf + 12u, 0);
        wr_u16_le(file_buf + 16u, 5u);
        /* neg_class_score <= 5 ? (text_chars <= 70 ? -400 : +400) : -600 */
        wr_node(file_buf + 18u + 0u * 8u, WEBR_FEAT_NEG_CLASS_SCORE, 0u, 5, 1u, 2u);
        wr_node(file_buf + 18u + 1u * 8u, WEBR_FEAT_TEXT_CHARS, 0u, 70, 3u, 4u);
        wr_node(file_buf + 18u + 2u * 8u, 0u, WEBR_GBDT_NODE_LEAF, -600, 0u, 0u);
        wr_node(file_buf + 18u + 3u * 8u, 0u, WEBR_GBDT_NODE_LEAF, -400, 0u, 0u);
        wr_node(file_buf + 18u + 4u * 8u, 0u, WEBR_GBDT_NODE_LEAF, 400, 0u, 0u);
    }

    webr_gbdt_forest_t custom;
    ASSERT_EQ_I64(webr_gbdt_load_buffer(file_buf, file_len, &custom), WEBR_OK);
    free(file_buf);

    webr_document_t *doc = parse_html_doc(k_english_div_soup_html, "https://techdaily.example/micro");
    ASSERT_TRUE(doc != NULL);

    webr_arena_t arena;
    webr_arena_init(&arena, 0u, NULL);

    webr_reader_result_t res;
    ASSERT_EQ_I64(webr_reader_extract(doc, "https://techdaily.example/micro", &custom, &arena, &res),
                  WEBR_OK);

    ASSERT_STR_EQ(res.page_type, "article");
    ASSERT_TRUE(res.body_markdown != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "pixel-perfect compositor") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "16-bit integer thresholds") != NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "SuperCloud GPU") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "Trending Now") == NULL);
    ASSERT_TRUE(strstr(res.body_markdown, "personalize content") == NULL);

    webr_arena_destroy(&arena);
    webr_doc_destroy(doc);
    webr_gbdt_free(&custom);
}

/* ==========================================================================
 * 6. Performance Benchmark: 200-Block Document (< 2 ms target)
 * ========================================================================== */

static void test_performance_benchmark_200_blocks(void) {
    webr_sbuf_t html;
    webr_sbuf_init(&html, NULL);
    webr_sbuf_append_str(&html,
        "<!DOCTYPE html><html><head><title>Large 200-Block Benchmark | PerfSite</title></head><body>"
        "<div class=\"nav-bar\">");
    for (int i = 0; i < 20; i++) {
        webr_sbuf_appendf(&html, "<div><a href=\"/n%d\">Navigation Section Link %d</a></div>", i, i);
    }
    webr_sbuf_append_str(&html, "</div><div class=\"content-body\"><h1>Performance Architecture</h1>");
    for (int i = 0; i < 100; i++) {
        webr_sbuf_appendf(&html,
            "<p>Paragraph %d examines deterministic memory budgets, cache-friendly tree layouts, "
            "and window-aware salience scoring across heterogeneous web pages without floating-point drift.</p>",
            i);
    }
    webr_sbuf_append_str(&html, "</div><div class=\"sidebar\">");
    for (int i = 0; i < 80; i++) {
        webr_sbuf_appendf(&html,
            "<div><a href=\"/s%d\">Related Trending Story Item Number %d For You</a></div>", i, i);
    }
    webr_sbuf_append_str(&html, "</div></body></html>");

    webr_document_t *doc = parse_html_doc(html.data, "https://perf.example/200");
    webr_sbuf_free(&html);
    ASSERT_TRUE(doc != NULL);

    /* Warmup */
    webr_arena_t arena;
    webr_arena_init(&arena, 0u, NULL);
    webr_reader_result_t res;
    ASSERT_EQ_I64(webr_reader_extract(doc, "https://perf.example/200", NULL, &arena, &res), WEBR_OK);
    ASSERT_TRUE(res.block_count >= 200u);
    ASSERT_TRUE(res.kept_blocks >= 100u);
    ASSERT_TRUE(res.pruned_blocks >= 95u);

    const uint32_t iters = 50u;
    uint64_t       t0    = webr_now_us();
    for (uint32_t k = 0; k < iters; k++) {
        webr_arena_reset(&arena);
        ASSERT_EQ_I64(webr_reader_extract(doc, "https://perf.example/200", NULL, &arena, &res),
                      WEBR_OK);
    }
    uint64_t elapsed_us = webr_now_us() - t0;
    uint64_t avg_us     = elapsed_us / iters;

    printf("  [BENCH] 200-block doc (%zu blocks, kept=%u, pruned=%u): avg %llu us/run (%.3f ms)\n",
           res.block_count, res.kept_blocks, res.pruned_blocks,
           (unsigned long long)avg_us, (double)avg_us / 1000.0);
    fflush(stdout);

    /* Note: ASan adds ~3-4x overhead; release build must stay well under 2000 us */
#if defined(__SANITIZE_ADDRESS__)
    ASSERT_TRUE(avg_us < 10000u);
#else
    ASSERT_TRUE(avg_us < 2000u);
#endif

    webr_arena_destroy(&arena);
    webr_doc_destroy(doc);
}

int main(void) {
    RUN_TEST(test_gbdt_loader_and_validation);
    RUN_TEST(test_english_div_soup_article);
    RUN_TEST(test_chinese_div_soup_article);
    RUN_TEST(test_non_article_listing_page);
    RUN_TEST(test_custom_webrm_model);
    RUN_TEST(test_performance_benchmark_200_blocks);

    printf("\ntest_reader summary: %d/%d passed\n",
           g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
