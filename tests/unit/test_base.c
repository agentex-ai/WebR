#include "webr/webr.h"
#include "../../src/base/webr_base.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Minimal Zero-Dependency C11 Test Harness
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

#define ASSERT_EQ_U64(actual, expected)                                              \
    do {                                                                             \
        uint64_t _a = (uint64_t)(actual);                                            \
        uint64_t _e = (uint64_t)(expected);                                          \
        if (_a != _e) {                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s (%llu) != %s (%llu)\n",                \
                    __FILE__, __LINE__, #actual, (unsigned long long)_a,             \
                    #expected, (unsigned long long)_e);                              \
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
        }                                                                            \
    } while (0)

/* ==========================================================================
 * 1. Arena & Budget Tests
 * ========================================================================== */

static void test_arena_basic_and_alignment(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_arena_t arena;
    webr_arena_init(&arena, 0, &budget);

    void *p1  = webr_arena_alloc_aligned(&arena, 1, 1);
    void *p8  = webr_arena_alloc_aligned(&arena, 7, 8);
    void *p16 = webr_arena_alloc_aligned(&arena, 13, 16);
    void *p64 = webr_arena_alloc_aligned(&arena, 33, 64);

    ASSERT_TRUE(p1 != NULL);
    ASSERT_TRUE(p8 != NULL && ((uintptr_t)p8 % 8u) == 0);
    ASSERT_TRUE(p16 != NULL && ((uintptr_t)p16 % 16u) == 0);
    ASSERT_TRUE(p64 != NULL && ((uintptr_t)p64 % 64u) == 0);

    uint8_t *z = (uint8_t *)webr_arena_calloc(&arena, 128, 1);
    ASSERT_TRUE(z != NULL);
    for (size_t i = 0; i < 128; i++) {
        ASSERT_EQ_U64(z[i], 0);
    }

    char *s1 = webr_arena_strdup(&arena, "hello webr");
    char *s2 = webr_arena_strndup(&arena, "abcdef", 3);
    ASSERT_STR_EQ(s1, "hello webr");
    ASSERT_STR_EQ(s2, "abc");

    /* Trigger multi-chunk allocation beyond 64 KB */
    void *big = webr_arena_alloc(&arena, 90000u);
    ASSERT_TRUE(big != NULL);
    memset(big, 0x5A, 90000u);

    /* Reset frees overflow chunk and reuses standard first chunk */
    webr_arena_reset(&arena);
    ASSERT_EQ_U64(arena.total_used, 0);
    ASSERT_TRUE(budget.used_bytes < 90000u);

    void *after_reset = webr_arena_alloc(&arena, 256u);
    ASSERT_TRUE(after_reset != NULL);

    webr_arena_destroy(&arena);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

static void test_arena_budget_cap(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 2048u);

    webr_arena_t arena;
    webr_arena_init(&arena, 65536u, &budget);

    /* Should clamp initial chunk to budget and succeed */
    void *a = webr_arena_alloc(&arena, 512u);
    ASSERT_TRUE(a != NULL);
    ASSERT_TRUE(budget.used_bytes <= 2048u);

    /* Exceeding remaining budget must return NULL cleanly */
    void *b = webr_arena_alloc(&arena, 4096u);
    ASSERT_TRUE(b == NULL);
    ASSERT_TRUE(budget.oom_count >= 1u);

    webr_arena_destroy(&arena);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

/* ==========================================================================
 * 2. Slab & Generational Node ID Tests
 * ========================================================================== */

typedef struct test_slot_item {
    uint64_t magic;
    uint32_t seq;
} test_slot_item_t;

static void test_slab_blocks_and_aba(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_slab_t slab;
    webr_slab_init(&slab, sizeof(test_slot_item_t), 64u, &budget);

    /* Allocate 200 items across 4 blocks; verify pointer stability */
    test_slot_item_t *ptrs[200];
    webr_node_id_t    ids[200];
    const uint16_t    doc_seq = 7u;

    for (uint32_t i = 0; i < 200u; i++) {
        ptrs[i] = (test_slot_item_t *)webr_slab_alloc(&slab, doc_seq, &ids[i]);
        ASSERT_TRUE(ptrs[i] != NULL);
        ASSERT_TRUE(ids[i] != WEBR_NODE_ID_NULL);
        ASSERT_EQ_U64(webr_node_id_doc_seq(ids[i]), doc_seq);
        ASSERT_EQ_U64(webr_node_id_gen(ids[i]), 1u);
        ASSERT_EQ_U64(webr_node_id_slot(ids[i]), i + 1u);
        ptrs[i]->magic = 0xCAFE0000ULL + i;
        ptrs[i]->seq   = i;
    }
    ASSERT_EQ_U64(webr_slab_live_count(&slab), 200u);
    ASSERT_EQ_U64(slab.block_count, 4u);

    /* Verify all block-0 pointers stayed intact and resolve identically */
    for (uint32_t i = 0; i < 200u; i++) {
        test_slot_item_t *resolved = (test_slot_item_t *)webr_slab_resolve(&slab, doc_seq, ids[i]);
        ASSERT_TRUE(resolved == ptrs[i]);
        ASSERT_EQ_U64(resolved->magic, 0xCAFE0000ULL + i);
        ASSERT_EQ_U64(resolved->seq, i);
    }

    /* Cross-document sequence mismatch must reject */
    ASSERT_TRUE(webr_slab_resolve(&slab, (uint16_t)(doc_seq + 1u), ids[0]) == NULL);

    /* Free slot 10 and test ABA detection on reuse */
    webr_node_id_t old_id   = ids[10];
    uint32_t       old_slot = webr_node_id_slot(old_id);
    uint16_t       old_gen  = webr_node_id_gen(old_id);

    ASSERT_TRUE(webr_slab_free_id(&slab, doc_seq, old_id));
    ASSERT_EQ_U64(webr_slab_live_count(&slab), 199u);
    /* Double-free must be rejected cleanly */
    ASSERT_TRUE(!webr_slab_free_id(&slab, doc_seq, old_id));
    ASSERT_TRUE(webr_slab_resolve(&slab, doc_seq, old_id) == NULL);

    webr_node_id_t    new_id   = WEBR_NODE_ID_NULL;
    test_slot_item_t *reused   = (test_slot_item_t *)webr_slab_alloc(&slab, doc_seq, &new_id);
    ASSERT_TRUE(reused == ptrs[10]);
    ASSERT_EQ_U64(webr_node_id_slot(new_id), old_slot);
    ASSERT_TRUE(webr_node_id_gen(new_id) == (uint16_t)(old_gen + 1u));
    /* Zero-initialized on reuse */
    ASSERT_EQ_U64(reused->magic, 0u);
    /* Stale handle must NOT resolve to reused slot (ABA prevented!) */
    ASSERT_TRUE(webr_slab_resolve(&slab, doc_seq, old_id) == NULL);
    ASSERT_TRUE(webr_slab_resolve(&slab, doc_seq, new_id) == reused);

    webr_slab_destroy(&slab);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

static void test_slab_budget_cap(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 128u);

    webr_slab_t slab;
    webr_slab_init(&slab, sizeof(test_slot_item_t), 4096u, &budget);

    webr_node_id_t id  = WEBR_NODE_ID_NULL;
    void          *ptr = webr_slab_alloc(&slab, 1u, &id);
    ASSERT_TRUE(ptr == NULL);
    ASSERT_EQ_U64(id, WEBR_NODE_ID_NULL);
    ASSERT_TRUE(budget.oom_count >= 1u);

    webr_slab_destroy(&slab);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

/* ==========================================================================
 * 3. Growable Buffer Tests
 * ========================================================================== */

static void test_sbuf_append_format_detach(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 4096u);

    webr_sbuf_t sb;
    webr_sbuf_init(&sb, &budget);

    ASSERT_TRUE(webr_sbuf_append_str(&sb, "hello"));
    ASSERT_TRUE(webr_sbuf_append_char(&sb, ' '));
    ASSERT_TRUE(webr_sbuf_appendf(&sb, "num=%d str=%s", 42, "world"));
    ASSERT_STR_EQ(sb.data, "hello num=42 str=world");
    ASSERT_EQ_U64(sb.len, strlen("hello num=42 str=world"));

    /* Exceeding budget must fail without losing existing contents */
    char big[5000];
    memset(big, 'x', sizeof(big));
    ASSERT_TRUE(!webr_sbuf_append(&sb, big, sizeof(big)));
    ASSERT_STR_EQ(sb.data, "hello num=42 str=world");

    webr_sbuf_clear(&sb);
    ASSERT_EQ_U64(sb.len, 0);
    ASSERT_TRUE(webr_sbuf_append_str(&sb, "reused"));

    webr_buf_t detached = { NULL, 0 };
    ASSERT_TRUE(webr_sbuf_detach(&sb, &detached));
    ASSERT_EQ_U64(budget.used_bytes, 0);
    ASSERT_STR_EQ(detached.data, "reused");
    ASSERT_EQ_U64(detached.len, 6u);

    webr_buf_free(&detached);
    ASSERT_TRUE(detached.data == NULL);
    ASSERT_EQ_U64(detached.len, 0);
    webr_sbuf_free(&sb);
}

/* ==========================================================================
 * 4. Robin-Hood HashMap Tests
 * ========================================================================== */

static void test_map_crud_resize_and_iter(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_map_t map;
    webr_map_init(&map, &budget);

    char key_buf[32];
    for (uintptr_t i = 1; i <= 500; i++) {
        (void)snprintf(key_buf, sizeof(key_buf), "key_%04u", (unsigned)i);
        void *old = (void *)0x1;
        ASSERT_TRUE(webr_map_set_cstr(&map, key_buf, (void *)i, &old));
        ASSERT_TRUE(old == NULL);
    }
    ASSERT_EQ_U64(webr_map_count(&map), 500u);

    /* Verify all 500 */
    for (uintptr_t i = 1; i <= 500; i++) {
        (void)snprintf(key_buf, sizeof(key_buf), "key_%04u", (unsigned)i);
        void *val = NULL;
        ASSERT_TRUE(webr_map_get_cstr(&map, key_buf, &val));
        ASSERT_EQ_U64((uintptr_t)val, i);
    }

    /* Overwrite key_0010 */
    void *prev = NULL;
    ASSERT_TRUE(webr_map_set_cstr(&map, "key_0010", (void *)(uintptr_t)9999u, &prev));
    ASSERT_EQ_U64((uintptr_t)prev, 10u);
    ASSERT_EQ_U64(webr_map_count(&map), 500u);

    /* Delete all odd keys (tests backward-shift deletion under collisions) */
    for (uintptr_t i = 1; i <= 500; i += 2) {
        (void)snprintf(key_buf, sizeof(key_buf), "key_%04u", (unsigned)i);
        void *removed = NULL;
        ASSERT_TRUE(webr_map_del_cstr(&map, key_buf, &removed));
        ASSERT_EQ_U64((uintptr_t)removed, i);
        ASSERT_TRUE(!webr_map_get_cstr(&map, key_buf, NULL));
    }
    ASSERT_EQ_U64(webr_map_count(&map), 250u);

    /* Verify every even key still intact */
    for (uintptr_t i = 2; i <= 500; i += 2) {
        (void)snprintf(key_buf, sizeof(key_buf), "key_%04u", (unsigned)i);
        void *val = NULL;
        ASSERT_TRUE(webr_map_get_cstr(&map, key_buf, &val));
        ASSERT_EQ_U64((uintptr_t)val, (i == 10u) ? 9999u : i);
    }

    /* Iterate and count */
    webr_map_iter_t it;
    webr_map_iter_init(&it, &map);
    webr_str_view_t k = { NULL, 0 };
    void           *v = NULL;
    size_t          seen = 0;
    while (webr_map_iter_next(&it, &k, &v)) {
        ASSERT_TRUE(k.ptr != NULL && k.len == 8u);
        ASSERT_TRUE(v != NULL);
        seen++;
    }
    ASSERT_EQ_U64(seen, 250u);

    webr_map_destroy(&map);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

/* ==========================================================================
 * 5. Time & Error State Tests
 * ========================================================================== */

static void test_time_monotonic_and_wall(void) {
    uint64_t t1_us = webr_now_us();
    uint64_t t1_ms = webr_now_ms();
    volatile uint64_t spin = 0;
    for (uint64_t i = 0; i < 10000u; i++) {
        spin += i;
    }
    (void)spin;
    uint64_t t2_us = webr_now_us();
    uint64_t t2_ms = webr_now_ms();

    ASSERT_TRUE(t2_us >= t1_us);
    ASSERT_TRUE(t2_ms >= t1_ms);

    double c_ms = webr_now_coarsened_ms(t1_us);
    ASSERT_TRUE(c_ms >= 0.0);
    /* Verify 0.1 ms quantization without libm dependency */
    double   tenths  = c_ms * 10.0;
    uint64_t rounded = (uint64_t)(tenths + 0.5);
    double   diff    = tenths - (double)rounded;
    ASSERT_TRUE(diff > -1e-6 && diff < 1e-6);

    int64_t wall = webr_wall_sec();
    ASSERT_TRUE(wall > 1700000000LL);
}

static void test_error_state(void) {
    webr_err_state_t err;
    webr_err_init(&err);

    const webr_error_info_t *info = webr_err_get(&err);
    ASSERT_TRUE(info != NULL);
    ASSERT_EQ_U64(info->code, WEBR_OK);
    ASSERT_STR_EQ(info->message, "");
    ASSERT_TRUE(info->detail_json == NULL);

    webr_err_set(&err, WEBR_ERR_NOT_FOUND, "node n42 missing");
    ASSERT_EQ_U64(info->code, WEBR_ERR_NOT_FOUND);
    ASSERT_STR_EQ(info->message, "node n42 missing");

    /* Self-aliasing overwrite safety */
    webr_err_set(&err, WEBR_ERR_STALE_NODE, info->message);
    ASSERT_EQ_U64(info->code, WEBR_ERR_STALE_NODE);
    ASSERT_STR_EQ(info->message, "node n42 missing");

    webr_err_setf(&err, WEBR_ERR_TIMEOUT, "timed out after %u ms", 250u);
    ASSERT_EQ_U64(info->code, WEBR_ERR_TIMEOUT);
    ASSERT_STR_EQ(info->message, "timed out after 250 ms");

    webr_err_set_ex(&err, WEBR_STATUS_ESCALATION_REQUIRED, WEBR_ESC_CHALLENGE, 403,
                    "challenge detected", "{\"kind\":\"turnstile\"}");
    ASSERT_EQ_U64(info->code, WEBR_STATUS_ESCALATION_REQUIRED);
    ASSERT_EQ_U64(info->escalation_reason, WEBR_ESC_CHALLENGE);
    ASSERT_EQ_U64(info->http_status, 403);
    ASSERT_STR_EQ(info->detail_json, "{\"kind\":\"turnstile\"}");

    webr_err_clear(&err);
    ASSERT_EQ_U64(info->code, WEBR_OK);
    ASSERT_STR_EQ(info->message, "");
    ASSERT_TRUE(info->detail_json == NULL);

    webr_err_destroy(&err);
}

/* ==========================================================================
 * 6. M0 Integration Smoke: Lexbor HTML/UTF-8 + Dual-Track APIR + yyjson
 * ========================================================================== */

static void test_m0_html_and_apir_snapshot(void) {
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;

    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);

    static const char html[] =
        "<!DOCTYPE html>"
        "<html lang=\"zh-CN\">"
        "<head>"
        "<meta charset=\"utf-8\">"
        "<title>测试页面 — WebR</title>"
        "<style>.sr { display: none; }</style>"
        "</head>"
        "<body>"
        "<main>"
        "<h1>你好，世界</h1>"
        "<p>欢迎使用 WebR 轻量级执行引擎。</p>"
        "<a href=\"/about\">关于我们</a>"
        "<form action=\"/login\" method=\"POST\">"
        "<input type=\"text\" placeholder=\"用户名\" value=\"alice\">"
        "<input type=\"password\" placeholder=\"密码\" value=\"topsecret\">"
        "<button type=\"submit\">登录</button>"
        "</form>"
        "<div hidden>secret hidden node</div>"
        "<span aria-hidden=\"true\">aria hidden text</span>"
        "</main>"
        "</body>"
        "</html>";

    ASSERT_EQ_U64(webr_page_load_html(page, html, sizeof(html) - 1u,
                                      "https://example.com/zh/index.html"), WEBR_OK);

    /* Track A: Zero-copy C view */
    webr_snapshot_opts_t opts;
    webr_snapshot_opts_init(&opts);
    webr_snapshot_t *snap = NULL;
    ASSERT_EQ_U64(webr_page_snapshot(page, &opts, &snap), WEBR_OK);
    ASSERT_TRUE(snap != NULL);
    ASSERT_EQ_U64(webr_snapshot_dom_epoch(snap), 1u);

    size_t count = webr_snapshot_node_count(snap);
    ASSERT_TRUE(count >= 6u);

    bool found_heading  = false;
    bool found_link     = false;
    bool found_button   = false;
    bool found_password = false;

    for (size_t i = 0; i < count; i++) {
        webr_agent_node_view_t v;
        ASSERT_TRUE(webr_snapshot_get_node(snap, i, &v));
        ASSERT_TRUE(v.source_node != WEBR_NODE_ID_NULL);
        if (v.role == WEBR_ROLE_HEADING && v.heading_level == 1 &&
            v.name.ptr && strcmp(v.name.ptr, "你好，世界") == 0) {
            found_heading = true;
        }
        if (v.role == WEBR_ROLE_LINK && (v.actions & WEBR_ACT_CLICK) &&
            v.value.ptr && strcmp(v.value.ptr, "https://example.com/about") == 0) {
            found_link = true;
        }
        if (v.role == WEBR_ROLE_BUTTON && (v.actions & WEBR_ACT_CLICK)) {
            found_button = true;
        }
        if (v.role == WEBR_ROLE_PASSWORD) {
            /* Password plaintext value must never be exposed */
            ASSERT_TRUE(v.value.ptr == NULL && v.value.len == 0);
            found_password = true;
        }
    }
    ASSERT_TRUE(found_heading);
    ASSERT_TRUE(found_link);
    ASSERT_TRUE(found_button);
    ASSERT_TRUE(found_password);

    /* Convert Track A to JSON via yyjson */
    webr_buf_t json_a = { NULL, 0 };
    ASSERT_EQ_U64(webr_snapshot_to_json(snap, &json_a), WEBR_OK);
    ASSERT_TRUE(json_a.data != NULL && json_a.len > 0);
    ASSERT_TRUE(strstr(json_a.data, "\"apir_version\":\"1.0\"") != NULL);
    ASSERT_TRUE(strstr(json_a.data, "https://example.com/zh/index.html") != NULL);
    ASSERT_TRUE(strstr(json_a.data, "你好，世界") != NULL);
    ASSERT_TRUE(strstr(json_a.data, "\"masked\":true") != NULL);
    ASSERT_TRUE(strstr(json_a.data, "topsecret") == NULL);
    ASSERT_TRUE(strstr(json_a.data, "secret hidden node") == NULL);
    ASSERT_TRUE(strstr(json_a.data, "aria hidden text") == NULL);

    /* Track B: One-shot JSON helper */
    webr_buf_t json_b = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, &opts, &json_b), WEBR_OK);
    ASSERT_EQ_U64(json_a.len, json_b.len);
    ASSERT_TRUE(memcmp(json_a.data, json_b.data, json_a.len) == 0);

    webr_buf_free(&json_a);
    webr_buf_free(&json_b);
    webr_snapshot_destroy(snap);

    /* Check M1 SSRF / action validation & unimplemented M3 tool stub */
    webr_buf_t stub_out = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_navigate(page, "http://127.0.0.1/", NULL), WEBR_ERR_SSRF_BLOCKED);
    ASSERT_EQ_U64(webr_page_act_json(page, "{}", 2, &stub_out), WEBR_ERR_INVALID_ARG);
    ASSERT_EQ_U64(webr_page_call_tool(page, "t", "{}", 2, false, &stub_out), WEBR_ERR_NOT_FOUND);
    ASSERT_TRUE(webr_session_last_error(session)->message[0] != '\0');

    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
}

/* ==========================================================================
 * 7. M0 Integration Smoke: QuickJS-NG Eval, Microtasks, OOM & Timeout
 * ========================================================================== */

static void test_m0_js_eval_and_fuses(void) {
    /* Part A: Basic eval, UTF-8 JSON, Promise microtasks, normal exception */
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;

    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);

    webr_buf_t out = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_eval_js(page, "1 + 2", 5, &out), WEBR_OK);
    ASSERT_STR_EQ(out.data, "3");
    webr_buf_free(&out);

    static const char obj_js[] = "({ ok: true, msg: '你好WebR' })";
    ASSERT_EQ_U64(webr_page_eval_js(page, obj_js, sizeof(obj_js) - 1u, &out), WEBR_OK);
    ASSERT_TRUE(strstr(out.data, "\"ok\":true") != NULL);
    ASSERT_TRUE(strstr(out.data, "你好WebR") != NULL);
    webr_buf_free(&out);

    static const char promise_js[] = "Promise.resolve(21).then(x => x * 2)";
    ASSERT_EQ_U64(webr_page_eval_js(page, promise_js, sizeof(promise_js) - 1u, &out), WEBR_OK);
    ASSERT_STR_EQ(out.data, "42");
    webr_buf_free(&out);

    static const char undef_js[] = "undefined";
    ASSERT_EQ_U64(webr_page_eval_js(page, undef_js, sizeof(undef_js) - 1u, &out), WEBR_OK);
    ASSERT_STR_EQ(out.data, "null");
    webr_buf_free(&out);

    static const char err_js[] = "throw new Error('boom')";
    ASSERT_EQ_U64(webr_page_eval_js(page, err_js, sizeof(err_js) - 1u, &out), WEBR_ERR_JS_EXCEPTION);
    ASSERT_TRUE(strstr(webr_session_last_error(session)->message, "boom") != NULL);

    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);

    /* Part B: OOM Memory Limit Fuse (2 MiB cap) */
    webr_engine_config_init(&cfg);
    cfg.default_js_mem_limit = 2u * 1024u * 1024u;
    engine  = NULL;
    session = NULL;
    page    = NULL;

    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);

    static const char oom_js[] =
        "var a = []; for (var i = 0; i < 20000; i++) { a.push('x'.repeat(4096)); } a.length;";
    webr_status_t oom_st = webr_page_eval_js(page, oom_js, sizeof(oom_js) - 1u, &out);
    ASSERT_EQ_U64(oom_st, WEBR_ERR_OOM);
    webr_buf_free(&out);

    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);

    /* Part C: Infinite-Loop CPU Interrupt Timeout Fuse (50 ms cap) */
    webr_engine_config_init(&cfg);
    cfg.default_timeout_ms = 50u;
    engine  = NULL;
    session = NULL;
    page    = NULL;

    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);

    uint64_t          t0      = webr_now_ms();
    static const char loop_js[] = "while (true) {}";
    webr_status_t     loop_st = webr_page_eval_js(page, loop_js, sizeof(loop_js) - 1u, &out);
    uint64_t          elapsed = webr_now_ms() - t0;

    ASSERT_EQ_U64(loop_st, WEBR_ERR_TIMEOUT);
    ASSERT_TRUE(elapsed < 2000u);
    webr_buf_free(&out);

    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
}

int main(void) {
    RUN_TEST(test_arena_basic_and_alignment);
    RUN_TEST(test_arena_budget_cap);
    RUN_TEST(test_slab_blocks_and_aba);
    RUN_TEST(test_slab_budget_cap);
    RUN_TEST(test_sbuf_append_format_detach);
    RUN_TEST(test_map_crud_resize_and_iter);
    RUN_TEST(test_time_monotonic_and_wall);
    RUN_TEST(test_error_state);
    RUN_TEST(test_m0_html_and_apir_snapshot);
    RUN_TEST(test_m0_js_eval_and_fuses);

    printf("========================================\n");
    printf("WebR M0 unit tests: %d run, %d failed\n", g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
