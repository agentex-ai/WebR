#include "webr/webr.h"
#include "base/webr_base.h"
#include "dom/webr_dom.h"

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

/* Helper: locate element slot by CSS selector */
static webr_node_slot_t *find_slot(webr_document_t *doc, const char *sel) {
    webr_node_id_t id = WEBR_NODE_ID_NULL;
    if (webr_dom_query_selector(doc, NULL, sel, strlen(sel), &id) != WEBR_OK) {
        return NULL;
    }
    return webr_doc_resolve_id(doc, id);
}

/* Helper: check element textContent equals expected UTF-8 string */
static bool node_text_equals(lxb_dom_node_t *node, const char *expected) {
    if (!node || !expected) {
        return false;
    }
    size_t      len = 0;
    lxb_char_t *txt = lxb_dom_node_text_content(node, &len);
    if (!txt) {
        return false;
    }
    bool ok = (len == strlen(expected)) && (memcmp(txt, expected, len) == 0);
    (void)lxb_dom_document_destroy_text(node->owner_document, txt);
    return ok;
}

/* ==========================================================================
 * 1. Streaming Chunk-by-Chunk HTML5 Parse (7 bytes at a time across tags)
 * ========================================================================== */

static void test_streaming_parse_7byte_chunks(void) {
    static const char html[] =
        "<!DOCTYPE html>"
        "<html lang=\"en\">"
        "<head><meta charset=\"utf-8\"><title>Chunked Test</title></head>"
        "<body>"
        "<main id=\"app\">"
        "<h1 id=\"title\">Hello WebR — 你好世界</h1>"
        "<div id=\"clk1\" onclick=\"doClick()\">Click 1</div>"
        "<div id=\"clk2\" onmousedown=\"doDown()\">Click 2</div>"
        "<div id=\"clk3\" onpointerdown=\"doPtr()\">Click 3</div>"
        "<div id=\"plain\">Plain</div>"
        "</main>"
        "</body>"
        "</html>";

    webr_document_t *doc = webr_doc_create(1u, 16u * 1024u * 1024u, "https://example.com/");
    ASSERT_TRUE(doc != NULL);

    ASSERT_EQ_U64(webr_doc_parse_begin(doc, NULL), WEBR_OK);

    size_t total = sizeof(html) - 1u;
    for (size_t off = 0; off < total; off += 7u) {
        size_t chunk = (total - off < 7u) ? (total - off) : 7u;
        ASSERT_EQ_U64(webr_doc_parse_chunk(doc, html + off, chunk), WEBR_OK);
    }

    ASSERT_EQ_U64(webr_doc_parse_end(doc), WEBR_OK);
    ASSERT_STR_EQ(doc->encoding_name, "UTF-8");
    ASSERT_TRUE(!doc->encoding_fallback);
    ASSERT_TRUE(doc->dom_epoch >= 1u);

    webr_node_slot_t *h1 = find_slot(doc, "#title");
    ASSERT_TRUE(h1 != NULL);
    ASSERT_TRUE((h1->flags & WEBR_NF_IN_TREE) != 0);
    ASSERT_TRUE(node_text_equals(h1->lxb_node, "Hello WebR — 你好世界"));

    webr_node_slot_t *c1 = find_slot(doc, "#clk1");
    webr_node_slot_t *c2 = find_slot(doc, "#clk2");
    webr_node_slot_t *c3 = find_slot(doc, "#clk3");
    webr_node_slot_t *pl = find_slot(doc, "#plain");
    ASSERT_TRUE(c1 && (c1->flags & WEBR_NF_HAS_CLICK_LISTENER) != 0);
    ASSERT_TRUE(c2 && (c2->flags & WEBR_NF_HAS_CLICK_LISTENER) != 0);
    ASSERT_TRUE(c3 && (c3->flags & WEBR_NF_HAS_CLICK_LISTENER) != 0);
    ASSERT_TRUE(pl && (pl->flags & WEBR_NF_HAS_CLICK_LISTENER) == 0);

    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 2. Charset Detection & Transcoding: GB18030, Shift-JIS, EUC-KR, UTF-16LE, Fallback
 * ========================================================================== */

static void test_charset_gb18030_meta_and_streaming(void) {
    /* "中文测试" in GB18030/GBK: D6 D0 CE C4 B2 E2 CA D4 */
    static const unsigned char raw[] =
        "<!DOCTYPE html><html><head>"
        "<meta charset=\"gb18030\">"
        "</head><body>"
        "<p id=\"cn\">\xD6\xD0\xCE\xC4\xB2\xE2\xCA\xD4</p>"
        "</body></html>";

    /* Expected UTF-8 bytes for "中文测试" */
    static const char expected_utf8[] = "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95";

    /* Test A: one-shot parse_buffer */
    webr_document_t *doc = webr_doc_create(2u, 0, "https://cn.example.com/");
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, (const char *)raw, sizeof(raw) - 1u, NULL), WEBR_OK);
    ASSERT_TRUE(!doc->encoding_fallback);
    ASSERT_STR_EQ(doc->encoding_name, "gb18030");

    webr_node_slot_t *p = find_slot(doc, "#cn");
    ASSERT_TRUE(p != NULL);
    ASSERT_TRUE(node_text_equals(p->lxb_node, expected_utf8));
    webr_doc_destroy(doc);

    /* Test B: 7-byte streaming chunks crossing <meta> and multibyte GB18030 chars,
     * using http-equiv="Content-Type" with mixed case and single quotes */
    static const unsigned char raw_http_equiv[] =
        "<!DOCTYPE html><html><head>"
        "<!-- <meta charset=\"utf-8\"> -->"
        "<META HTTP-EQUIV='Content-Type' CONTENT='text/html; charset=GBK'>"
        "</head><body>"
        "<div id=\"cn2\">\xD6\xD0\xCE\xC4\xB2\xE2\xCA\xD4</div>"
        "</body></html>";

    doc = webr_doc_create(3u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_begin(doc, NULL), WEBR_OK);
    size_t len = sizeof(raw_http_equiv) - 1u;
    for (size_t off = 0; off < len; off += 7u) {
        size_t chunk = (len - off < 7u) ? (len - off) : 7u;
        ASSERT_EQ_U64(webr_doc_parse_chunk(doc, (const char *)raw_http_equiv + off, chunk), WEBR_OK);
    }
    ASSERT_EQ_U64(webr_doc_parse_end(doc), WEBR_OK);
    ASSERT_TRUE(!doc->encoding_fallback);
    ASSERT_STR_EQ(doc->encoding_name, "GBK");

    webr_node_slot_t *d2 = find_slot(doc, "#cn2");
    ASSERT_TRUE(d2 != NULL);
    ASSERT_TRUE(node_text_equals(d2->lxb_node, expected_utf8));
    webr_doc_destroy(doc);
}

static void test_charset_shift_jis_euc_kr_bom_and_fallback(void) {
    /* "テスト" in Shift_JIS: 83 65 83 58 83 67 */
    static const unsigned char sjis_html[] =
        "<!DOCTYPE html><html><body>"
        "<span id=\"jp\">\x83\x65\x83\x58\x83\x67</span>"
        "</body></html>";
    static const char expected_jp_utf8[] = "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";

    webr_document_t *doc = webr_doc_create(4u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_begin(doc, "shift_jis"), WEBR_OK);
    size_t slen = sizeof(sjis_html) - 1u;
    for (size_t off = 0; off < slen; off += 5u) {
        size_t chunk = (slen - off < 5u) ? (slen - off) : 5u;
        ASSERT_EQ_U64(webr_doc_parse_chunk(doc, (const char *)sjis_html + off, chunk), WEBR_OK);
    }
    ASSERT_EQ_U64(webr_doc_parse_end(doc), WEBR_OK);
    ASSERT_TRUE(!doc->encoding_fallback);
    ASSERT_STR_EQ(doc->encoding_name, "Shift_JIS");

    webr_node_slot_t *jp = find_slot(doc, "#jp");
    ASSERT_TRUE(jp != NULL);
    ASSERT_TRUE(node_text_equals(jp->lxb_node, expected_jp_utf8));
    webr_doc_destroy(doc);

    /* EUC-KR: "한글" (C7 D1 B1 DB) -> UTF-8 ED 95 9C EA B8 80 */
    static const unsigned char euckr_html[] =
        "<!DOCTYPE html><html><body><p id=\"kr\">\xC7\xD1\xB1\xDB</p></body></html>";
    static const char expected_kr_utf8[] = "\xED\x95\x9C\xEA\xB8\x80";

    doc = webr_doc_create(5u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, (const char *)euckr_html, sizeof(euckr_html) - 1u,
                                        "text/html; charset=euc-kr"), WEBR_OK);
    ASSERT_TRUE(!doc->encoding_fallback);
    ASSERT_STR_EQ(doc->encoding_name, "EUC-KR");
    webr_node_slot_t *kr = find_slot(doc, "#kr");
    ASSERT_TRUE(kr != NULL);
    ASSERT_TRUE(node_text_equals(kr->lxb_node, expected_kr_utf8));
    webr_doc_destroy(doc);

    /* UTF-16LE BOM sniffing: "<p id='u'>OK</p>" */
    static const char ascii_src[] = "<p id=\"u\">OK</p>";
    uint8_t utf16le[2 + (sizeof(ascii_src) - 1u) * 2u];
    utf16le[0] = 0xFFu;
    utf16le[1] = 0xFEu;
    for (size_t i = 0; i < sizeof(ascii_src) - 1u; i++) {
        utf16le[2u + i * 2u]      = (uint8_t)ascii_src[i];
        utf16le[2u + i * 2u + 1u] = 0x00u;
    }

    doc = webr_doc_create(6u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, (const char *)utf16le, sizeof(utf16le), NULL), WEBR_OK);
    ASSERT_TRUE(!doc->encoding_fallback);
    ASSERT_STR_EQ(doc->encoding_name, "UTF-16LE");
    webr_node_slot_t *u = find_slot(doc, "#u");
    ASSERT_TRUE(u != NULL && node_text_equals(u->lxb_node, "OK"));
    webr_doc_destroy(doc);

    /* Unsupported rare legacy charset fallback (KOI8-R is trimmed in lexbor_encoding_res.c) */
    static const char legacy_html[] = "<html><body><p id=\"fb\">ASCII fallback</p></body></html>";
    doc = webr_doc_create(7u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, legacy_html, sizeof(legacy_html) - 1u, "koi8-r"), WEBR_OK);
    ASSERT_TRUE(doc->encoding_fallback);
    ASSERT_STR_EQ(doc->encoding_name, "UTF-8");
    webr_node_slot_t *fb = find_slot(doc, "#fb");
    ASSERT_TRUE(fb != NULL && node_text_equals(fb->lxb_node, "ASCII fallback"));
    webr_doc_destroy(doc);

    /* Windows-1252 (0x80 = Euro U+20AC, 0xE9 = e-acute U+00E9) */
    static const unsigned char w1252_html[] =
        "<html><body><p id=\"w\">\x80" "99 caf\xE9</p></body></html>";
    static const char expected_w1252[] = "\xE2\x82\xAC" "99 caf\xC3\xA9";

    doc = webr_doc_create(8u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, (const char *)w1252_html, sizeof(w1252_html) - 1u,
                                        "windows-1252"), WEBR_OK);
    ASSERT_TRUE(!doc->encoding_fallback);
    ASSERT_STR_EQ(doc->encoding_name, "windows-1252");
    webr_node_slot_t *w = find_slot(doc, "#w");
    ASSERT_TRUE(w != NULL && node_text_equals(w->lxb_node, expected_w1252));
    webr_doc_destroy(doc);

    /* UTF-8 BOM split across 1-byte chunks + > 1024 bytes streaming payload */
    static const char bom_prefix[] = "\xEF\xBB\xBF<!DOCTYPE html><html><body>";
    webr_sbuf_t big_utf8;
    webr_sbuf_init(&big_utf8, NULL);
    ASSERT_TRUE(webr_sbuf_append(&big_utf8, bom_prefix, sizeof(bom_prefix) - 1u));
    for (int i = 0; i < 60; i++) {
        ASSERT_TRUE(webr_sbuf_append_str(&big_utf8, "<p>padding-paragraph-0123456789</p>"));
    }
    ASSERT_TRUE(webr_sbuf_append_str(&big_utf8, "<div id=\"tail\">END</div></body></html>"));

    doc = webr_doc_create(9u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_begin(doc, NULL), WEBR_OK);
    ASSERT_EQ_U64(webr_doc_parse_chunk(doc, big_utf8.data, 1u), WEBR_OK);
    ASSERT_EQ_U64(webr_doc_parse_chunk(doc, big_utf8.data + 1u, 1u), WEBR_OK);
    for (size_t off = 2u; off < big_utf8.len; off += 13u) {
        size_t chunk = (big_utf8.len - off < 13u) ? (big_utf8.len - off) : 13u;
        ASSERT_EQ_U64(webr_doc_parse_chunk(doc, big_utf8.data + off, chunk), WEBR_OK);
    }
    ASSERT_EQ_U64(webr_doc_parse_end(doc), WEBR_OK);
    ASSERT_STR_EQ(doc->encoding_name, "UTF-8");
    ASSERT_TRUE(!doc->encoding_fallback);
    webr_node_slot_t *tail = find_slot(doc, "#tail");
    ASSERT_TRUE(tail != NULL && node_text_equals(tail->lxb_node, "END"));
    webr_sbuf_free(&big_utf8);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 3. Generational Node Handle Resolution & Cross-Doc / Stale Rejection
 * ========================================================================== */

static void test_generational_handles(void) {
    static const char html[] = "<html><body><div id=\"box\"><span>old</span></div></body></html>";

    webr_document_t *doc1 = webr_doc_create(10u, 0, NULL);
    webr_document_t *doc2 = webr_doc_create(11u, 0, NULL);
    ASSERT_TRUE(doc1 != NULL && doc2 != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc1, html, sizeof(html) - 1u, NULL), WEBR_OK);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc2, html, sizeof(html) - 1u, NULL), WEBR_OK);

    webr_node_id_t box_id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc1, NULL, "#box", 4, &box_id), WEBR_OK);
    ASSERT_TRUE(box_id != WEBR_NODE_ID_NULL);
    ASSERT_EQ_U64(webr_node_id_doc_seq(box_id), 10u);

    webr_node_slot_t *box_slot = webr_doc_resolve_id(doc1, box_id);
    ASSERT_TRUE(box_slot != NULL);
    /* O(1) lookup via lxb_node->user matches */
    ASSERT_TRUE(webr_doc_slot_for_lxb(doc1, box_slot->lxb_node) == box_slot);
    ASSERT_EQ_U64(webr_doc_id_for_lxb(doc1, box_slot->lxb_node), box_id);

    /* Cross-document rejection */
    ASSERT_TRUE(webr_doc_resolve_id(doc2, box_id) == NULL);

    /* Invalid IDs rejected */
    ASSERT_TRUE(webr_doc_resolve_id(doc1, WEBR_NODE_ID_NULL) == NULL);
    webr_node_id_t wrong_gen = webr_node_id_make(10u, (uint16_t)(box_slot->gen + 1u), box_slot->slot_idx);
    ASSERT_TRUE(webr_doc_resolve_id(doc1, wrong_gen) == NULL);
    webr_node_id_t oob_slot = webr_node_id_make(10u, 1u, 999999u);
    ASSERT_TRUE(webr_doc_resolve_id(doc1, oob_slot) == NULL);

    /* Stale child rejection after webr_dom_set_text replaces descendants */
    webr_node_id_t span_id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc1, NULL, "#box span", 9, &span_id), WEBR_OK);
    ASSERT_TRUE(webr_doc_resolve_id(doc1, span_id) != NULL);

    ASSERT_EQ_U64(webr_dom_set_text(doc1, box_slot, "replaced", 8), WEBR_OK);
    ASSERT_TRUE(webr_doc_resolve_id(doc1, span_id) == NULL);
    ASSERT_TRUE(node_text_equals(box_slot->lxb_node, "replaced"));

    webr_doc_destroy(doc1);
    webr_doc_destroy(doc2);
}

/* ==========================================================================
 * 4. Dirty Form State, Form Reset, Disabled & Inert Helpers
 * ========================================================================== */

static void test_form_state_reset_and_helpers(void) {
    static const char html[] =
        "<html><body>"
        "<form id=\"f\">"
        "  <input id=\"name\" type=\"text\" value=\"alice\">"
        "  <textarea id=\"bio\">default bio</textarea>"
        "  <input id=\"agree\" type=\"checkbox\" checked>"
        "  <select id=\"sel\">"
        "    <option id=\"o1\" value=\"a\" selected>A</option>"
        "    <option id=\"o2\" value=\"b\">B</option>"
        "  </select>"
        "  <fieldset disabled>"
        "    <legend><input id=\"in_legend\" type=\"text\"></legend>"
        "    <input id=\"in_fs\" type=\"text\">"
        "  </fieldset>"
        "  <button id=\"dis_btn\" disabled>Nope</button>"
        "</form>"
        "<div inert><button id=\"inert_btn\">Inert</button></div>"
        "</body></html>";

    webr_document_t *doc = webr_doc_create(20u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, html, sizeof(html) - 1u, NULL), WEBR_OK);

    webr_node_slot_t *form  = find_slot(doc, "#f");
    webr_node_slot_t *inp   = find_slot(doc, "#name");
    webr_node_slot_t *ta    = find_slot(doc, "#bio");
    webr_node_slot_t *cb    = find_slot(doc, "#agree");
    webr_node_slot_t *o1    = find_slot(doc, "#o1");
    webr_node_slot_t *o2    = find_slot(doc, "#o2");
    webr_node_slot_t *in_lg = find_slot(doc, "#in_legend");
    webr_node_slot_t *in_fs = find_slot(doc, "#in_fs");
    webr_node_slot_t *dbtn  = find_slot(doc, "#dis_btn");
    webr_node_slot_t *ibtn  = find_slot(doc, "#inert_btn");

    ASSERT_TRUE(form && inp && ta && cb && o1 && o2 && in_lg && in_fs && dbtn && ibtn);

    /* Initial attribute-derived states */
    webr_str_view_t v = webr_dom_get_input_value(doc, inp);
    ASSERT_EQ_U64(v.len, 5u);
    ASSERT_TRUE(memcmp(v.ptr, "alice", 5u) == 0);

    v = webr_dom_get_input_value(doc, ta);
    ASSERT_EQ_U64(v.len, 11u);
    ASSERT_TRUE(memcmp(v.ptr, "default bio", 11u) == 0);

    ASSERT_TRUE(webr_dom_get_input_checked(cb));
    ASSERT_TRUE(webr_dom_get_option_selected(o1));
    ASSERT_TRUE(!webr_dom_get_option_selected(o2));

    /* Mutate dirty values/states — HTML attributes must remain unchanged */
    ASSERT_EQ_U64(webr_dom_set_dirty_value(doc, inp, "bob", 3u), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_set_dirty_value(doc, ta, "edited bio", 10u), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_set_checked(doc, cb, false), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_set_selected(doc, o1, false), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_set_selected(doc, o2, true), WEBR_OK);

    v = webr_dom_get_input_value(doc, inp);
    ASSERT_EQ_U64(v.len, 3u);
    ASSERT_TRUE(memcmp(v.ptr, "bob", 3u) == 0);
    webr_str_view_t attr_v = webr_dom_get_attr(lxb_dom_interface_element(inp->lxb_node), "value");
    ASSERT_EQ_U64(attr_v.len, 5u);
    ASSERT_TRUE(memcmp(attr_v.ptr, "alice", 5u) == 0);

    v = webr_dom_get_input_value(doc, ta);
    ASSERT_EQ_U64(v.len, 10u);
    ASSERT_TRUE(memcmp(v.ptr, "edited bio", 10u) == 0);
    ASSERT_TRUE(!webr_dom_get_input_checked(cb));
    ASSERT_TRUE(!webr_dom_get_option_selected(o1));
    ASSERT_TRUE(webr_dom_get_option_selected(o2));

    /* Clearing dirty_value to empty string must not fall back to HTML value attribute */
    ASSERT_EQ_U64(webr_dom_set_dirty_value(doc, inp, "", 0u), WEBR_OK);
    v = webr_dom_get_input_value(doc, inp);
    ASSERT_EQ_U64(v.len, 0u);
    ASSERT_TRUE(v.ptr != NULL && v.ptr[0] == '\0');

    /* Reset form -> reverts cleanly to HTML attributes & text content */
    ASSERT_EQ_U64(webr_dom_reset_form(doc, lxb_dom_interface_element(form->lxb_node)), WEBR_OK);

    v = webr_dom_get_input_value(doc, inp);
    ASSERT_EQ_U64(v.len, 5u);
    ASSERT_TRUE(memcmp(v.ptr, "alice", 5u) == 0);
    v = webr_dom_get_input_value(doc, ta);
    ASSERT_EQ_U64(v.len, 11u);
    ASSERT_TRUE(memcmp(v.ptr, "default bio", 11u) == 0);
    ASSERT_TRUE(webr_dom_get_input_checked(cb));
    ASSERT_TRUE(webr_dom_get_option_selected(o1));
    ASSERT_TRUE(!webr_dom_get_option_selected(o2));

    /* Disabled & Inert checks */
    ASSERT_TRUE(!webr_dom_is_disabled(lxb_dom_interface_element(inp->lxb_node)));
    ASSERT_TRUE(webr_dom_is_disabled(lxb_dom_interface_element(dbtn->lxb_node)));
    ASSERT_TRUE(webr_dom_is_disabled(lxb_dom_interface_element(in_fs->lxb_node)));
    ASSERT_TRUE(!webr_dom_is_disabled(lxb_dom_interface_element(in_lg->lxb_node)));

    ASSERT_TRUE(!webr_dom_is_inert(lxb_dom_interface_element(dbtn->lxb_node)));
    ASSERT_TRUE(webr_dom_is_inert(lxb_dom_interface_element(ibtn->lxb_node)));

    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 5. Mutation Journal, dom_epoch, style_epoch & Ring Overflow
 * ========================================================================== */

static void test_mutation_journal_and_epochs(void) {
    static const char html[] =
        "<html><head><style id=\"st\">.dyn { display: block; }</style></head>"
        "<body><div id=\"target\" class=\"dyn\">Hi</div></body></html>";

    webr_document_t *doc = webr_doc_create(30u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, html, sizeof(html) - 1u, NULL), WEBR_OK);

    webr_node_slot_t *target = find_slot(doc, "#target");
    webr_node_slot_t *st_el  = find_slot(doc, "#st");
    ASSERT_TRUE(target && st_el);
    ASSERT_TRUE(webr_style_is_visible(doc, target));

    uint64_t de0 = doc->dom_epoch;
    uint32_t se0 = doc->style_epoch;

    /* Non-style attr bumps dom_epoch only, not style_epoch */
    ASSERT_EQ_U64(webr_dom_set_attr(doc, target, "data-k", 6, "1", 1), WEBR_OK);
    ASSERT_EQ_U64(doc->dom_epoch, de0 + 1u);
    ASSERT_EQ_U64(doc->style_epoch, se0);

    /* Style-affecting attr bumps both dom_epoch and style_epoch */
    ASSERT_EQ_U64(webr_dom_set_attr(doc, target, "hidden", 6, "", 0), WEBR_OK);
    ASSERT_EQ_U64(doc->dom_epoch, de0 + 2u);
    ASSERT_TRUE(doc->style_epoch > se0);
    ASSERT_TRUE(!webr_style_is_visible(doc, target));

    uint32_t se1 = doc->style_epoch;
    ASSERT_EQ_U64(webr_dom_remove_attr(doc, target, "hidden", 6), WEBR_OK);
    ASSERT_TRUE(doc->style_epoch > se1);
    ASSERT_TRUE(webr_style_is_visible(doc, target));

    /* Dynamic <style> text update bumps style_epoch and re-collects CSS */
    uint32_t se2 = doc->style_epoch;
    static const char new_css[] = ".dyn { display: none; }";
    ASSERT_EQ_U64(webr_dom_set_text(doc, st_el, new_css, sizeof(new_css) - 1u), WEBR_OK);
    ASSERT_TRUE(doc->style_epoch > se2);
    ASSERT_TRUE(!webr_style_is_visible(doc, target));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, target));

    /* Test inline onclick mutation updates WEBR_NF_HAS_CLICK_LISTENER */
    ASSERT_TRUE((target->flags & WEBR_NF_HAS_CLICK_LISTENER) == 0);
    ASSERT_EQ_U64(webr_dom_set_attr(doc, target, "onclick", 7, "f()", 3), WEBR_OK);
    ASSERT_TRUE((target->flags & WEBR_NF_HAS_CLICK_LISTENER) != 0);
    ASSERT_EQ_U64(webr_dom_remove_attr(doc, target, "onclick", 7), WEBR_OK);
    ASSERT_TRUE((target->flags & WEBR_NF_HAS_CLICK_LISTENER) == 0);

    /* Fill journal up to WEBR_DOM_JOURNAL_CAP (2048), verify no overflow until 2049th */
    ASSERT_TRUE(!doc->journal_overflow);
    while (doc->journal_count < WEBR_DOM_JOURNAL_CAP) {
        ASSERT_EQ_U64(webr_dom_set_attr(doc, target, "title", 5, "x", 1), WEBR_OK);
    }
    ASSERT_EQ_U64(doc->journal_count, WEBR_DOM_JOURNAL_CAP);
    ASSERT_TRUE(!doc->journal_overflow);

    /* Next mutation wraps around and sets journal_overflow = true */
    uint64_t pre_ovf_epoch = doc->dom_epoch;
    ASSERT_EQ_U64(webr_dom_set_attr(doc, target, "title", 5, "y", 1), WEBR_OK);
    ASSERT_TRUE(doc->journal_overflow);
    ASSERT_EQ_U64(doc->journal_count, WEBR_DOM_JOURNAL_CAP);
    ASSERT_EQ_U64(doc->journal[0].epoch, pre_ovf_epoch + 1u);
    ASSERT_EQ_U64(doc->journal[0].kind, WEBR_MUT_ATTR);

    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 6. Min-Style 7-Property Visibility, Inheritance, Cascade & @media Tests
 * ========================================================================== */

static void test_minstyle_7_properties_and_cascade(void) {
    static const char html_head[] =
        "<!DOCTYPE html><html><head>"
        "<style>"
        "  /* Comments & ignored at-rules must not disrupt parsing */"
        "  @charset \"utf-8\";"
        "  @import url('ignored.css');"
        "  @font-face { font-family: 'F'; src: url('f.woff2'); display: none; }"
        "  @keyframes spin { from { opacity: 0; } to { opacity: 1; } }"
        ""
        "  /* Specificity cascade: tag < .class < #id < inline < !important */"
        "  p { display: none; color: red; margin: 10px; }"
        "  .cls-show { display: block; }"
        "  #id-hide { display: none; }"
        "  #imp-hide { display: none !important; }"
        "  #imp-inline-beat { display: none !important; }"
        ""
        "  /* Media queries against virtual 1280x800 viewport */"
        "  @media print { #print-only { display: none; } }"
        "  @media (max-width: 767px) { #mobile-rule { display: none; } }"
        "  @media (min-width: 1024px) { #desktop-rule { display: none; } }"
        "  @media screen and (min-width: 800px) { #screen-rule { opacity: 0; } }"
        ""
        "  /* Pseudo-elements must not hide host element */"
        "  #pseudo-host::before { display: none; }"
        "  #pseudo-host::after { visibility: hidden; }"
        ""
        "  /* Visibility, opacity, pointer-events, content-visibility, cursor */"
        "  #vis-parent { visibility: hidden; }"
        "  #vis-child-show { visibility: visible; }"
        "  #op-zero { opacity: 0.0; }"
        "  #op-half { opacity: 0.5; }"
        "  #pe-none { pointer-events: none; }"
        "  #pe-auto { pointer-events: auto; }"
        "  #cv-hidden { content-visibility: hidden; }"
        "  #cur-ptr { cursor: pointer; }"
        "  #cur-def { cursor: default; }"
        ""
        "  /* Combinators & pseudo-classes */"
        "  ul > li.gone { display: none; }"
        "  .lead + .adj { visibility: hidden; }"
        "  .trig ~ .gen { opacity: 0; }"
        "  div.box:not(.keep) { display: none; }"
        "  #chk:checked + #chk-panel { display: block; }"
        "  #chk-panel { display: none; }"
        "  button:disabled { pointer-events: none; }"
        "  div.maybe-empty:empty { display: none; }"
        "  ul#fl > li:first-child { cursor: pointer; }"
        "  ul#fl > li:last-child { opacity: 0; }"
        "  [data-tags~=\"secret\"] { display: none; }"
        "</style>"
        "</head>";

    static const char html_body[] =
        "<body>"
        "  <!-- 1. display:none subtree pruning -->"
        "  <div id=\"dnone\" style=\"display: none\">"
        "    <span id=\"dnone-child\" style=\"display: block\">pruned</span>"
        "  </div>"
        ""
        "  <!-- 2. visibility:hidden + descendant visibility:visible -->"
        "  <div id=\"vis-parent\">"
        "    <span id=\"vis-child-inh\">still hidden</span>"
        "    <span id=\"vis-child-show\">visible again</span>"
        "  </div>"
        ""
        "  <!-- 3. Cascade hierarchy -->"
        "  <p id=\"tag-only\">hidden by tag</p>"
        "  <p id=\"cls-wins\" class=\"cls-show\">class beats tag</p>"
        "  <p id=\"id-hide\" class=\"cls-show\">id beats class</p>"
        "  <p id=\"imp-hide\" class=\"cls-show\" style=\"display: block\">important beats inline</p>"
        "  <p id=\"imp-inline-beat\" style=\"display: block !important\">inline important wins</p>"
        ""
        "  <!-- 4. @media rules -->"
        "  <div id=\"print-only\">stay visible</div>"
        "  <div id=\"mobile-rule\">stay visible on 1280</div>"
        "  <div id=\"desktop-rule\">hidden on 1280</div>"
        "  <div id=\"screen-rule\">opacity 0 on 1280</div>"
        "  <div id=\"pseudo-host\">host stays visible</div>"
        ""
        "  <!-- 5. opacity, pointer-events, content-visibility, cursor -->"
        "  <div id=\"op-zero\"><span id=\"op-zero-child\">transparent</span></div>"
        "  <div id=\"op-half\">half visible</div>"
        "  <div id=\"pe-none\"><span id=\"pe-child\">inh</span><button id=\"pe-auto\">ok</button></div>"
        "  <div id=\"cv-hidden\"><span id=\"cv-child\">pruned</span></div>"
        "  <div id=\"cur-ptr\"><span id=\"cur-child\">ptr</span><em id=\"cur-def\">def</em></div>"
        ""
        "  <!-- 6. HTML semantic hidden -->"
        "  <div id=\"attr-hidden\" hidden><span id=\"attr-hidden-child\">h</span></div>"
        "  <div id=\"aria-hidden\" aria-hidden=\"true\"><span id=\"aria-hidden-child\">a</span></div>"
        "  <div id=\"inert-div\" inert><span id=\"inert-child\">i</span></div>"
        "  <template id=\"tpl\"><div>tpl</div></template>"
        "  <script id=\"scr\">var x = 1;</script>"
        "  <noscript id=\"noscr\">no js</noscript>"
        ""
        "  <!-- 7. Combinators & pseudo-classes -->"
        "  <ul><li id=\"li-gone\" class=\"gone\">x</li><li id=\"li-ok\">y</li></ul>"
        "  <div class=\"lead\"></div><div id=\"adj-t\" class=\"adj\">adj</div>"
        "  <div class=\"trig\"></div><span>mid</span><div id=\"gen-t\" class=\"gen\">gen</div>"
        "  <div id=\"not-drop\" class=\"box\">drop</div>"
        "  <div id=\"not-keep\" class=\"box keep\">keep</div>"
        "  <input id=\"chk\" type=\"checkbox\"><div id=\"chk-panel\">panel</div>"
        "  <button id=\"dis-pe\" disabled>disabled</button>"
        "  <div id=\"empty-yes\" class=\"maybe-empty\"></div>"
        "  <div id=\"empty-no\" class=\"maybe-empty\">text</div>"
        "  <ul id=\"fl\"><li id=\"fl-first\">1</li><li id=\"fl-mid\">2</li><li id=\"fl-last\">3</li></ul>"
        "  <div id=\"attr-word\" data-tags=\"public secret internal\">shh</div>"
        "</body></html>";

    webr_document_t *doc = webr_doc_create(40u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_begin(doc, NULL), WEBR_OK);
    ASSERT_EQ_U64(webr_doc_parse_chunk(doc, html_head, sizeof(html_head) - 1u), WEBR_OK);
    ASSERT_EQ_U64(webr_doc_parse_chunk(doc, html_body, sizeof(html_body) - 1u), WEBR_OK);
    ASSERT_EQ_U64(webr_doc_parse_end(doc), WEBR_OK);

    /* 1. display:none subtree pruning */
    webr_node_slot_t *dnone       = find_slot(doc, "#dnone");
    webr_node_slot_t *dnone_child = find_slot(doc, "#dnone-child");
    ASSERT_TRUE(dnone && dnone_child);
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, dnone));
    ASSERT_TRUE(!webr_style_is_visible(doc, dnone));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, dnone_child));
    ASSERT_TRUE(!webr_style_is_visible(doc, dnone_child));

    /* 2. visibility:hidden + descendant visibility:visible override */
    webr_node_slot_t *vis_p  = find_slot(doc, "#vis-parent");
    webr_node_slot_t *vis_ci = find_slot(doc, "#vis-child-inh");
    webr_node_slot_t *vis_cs = find_slot(doc, "#vis-child-show");
    ASSERT_TRUE(vis_p && vis_ci && vis_cs);
    ASSERT_TRUE(!webr_style_is_subtree_pruned(doc, vis_p));
    ASSERT_TRUE(!webr_style_is_visible(doc, vis_p));
    ASSERT_TRUE(!webr_style_is_visible(doc, vis_ci));
    ASSERT_TRUE(webr_style_is_visible(doc, vis_cs));

    /* 3. Cascade: tag < .class < #id < inline < !important */
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#tag-only")));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#cls-wins")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#id-hide")));
    /* Now give #id-hide inline style="display: block" -> inline beats #id! */
    webr_node_slot_t *id_hide = find_slot(doc, "#id-hide");
    ASSERT_EQ_U64(webr_dom_set_attr(doc, id_hide, "style", 5, "display: block", 14), WEBR_OK);
    ASSERT_TRUE(webr_style_is_visible(doc, id_hide));
    /* !important in stylesheet beats inline style="display: block" */
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#imp-hide")));
    /* inline !important beats stylesheet !important */
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#imp-inline-beat")));

    /* 4. @media rules & pseudo-elements */
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#print-only")));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#mobile-rule")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#desktop-rule")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#screen-rule")));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#pseudo-host")));

    /* 5. opacity, pointer-events, content-visibility, cursor */
    webr_node_slot_t *op0  = find_slot(doc, "#op-zero");
    webr_node_slot_t *op0c = find_slot(doc, "#op-zero-child");
    ASSERT_TRUE(!webr_style_is_visible(doc, op0));
    ASSERT_TRUE(!webr_style_is_subtree_pruned(doc, op0));
    ASSERT_TRUE((webr_style_eval_slot(doc, op0) & WEBR_STYLE_OPACITY_ZERO) != 0);
    ASSERT_TRUE(!webr_style_is_visible(doc, op0c));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#op-half")));

    ASSERT_TRUE(webr_style_is_pointer_none(doc, find_slot(doc, "#pe-none")));
    ASSERT_TRUE(webr_style_is_pointer_none(doc, find_slot(doc, "#pe-child")));
    ASSERT_TRUE(!webr_style_is_pointer_none(doc, find_slot(doc, "#pe-auto")));

    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#cv-hidden")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#cv-child")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#cv-child")));

    ASSERT_TRUE(webr_style_is_cursor_pointer(doc, find_slot(doc, "#cur-ptr")));
    ASSERT_TRUE(webr_style_is_cursor_pointer(doc, find_slot(doc, "#cur-child")));
    ASSERT_TRUE(!webr_style_is_cursor_pointer(doc, find_slot(doc, "#cur-def")));

    /* 6. Semantic hidden: [hidden], aria-hidden="true", inert, template/script/style/noscript/head */
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#attr-hidden")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#attr-hidden-child")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#aria-hidden")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#aria-hidden-child")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#inert-div")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#inert-child")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#tpl")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#scr")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "style")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "#noscr")));
    ASSERT_TRUE(webr_style_is_subtree_pruned(doc, find_slot(doc, "head")));

    /* 7. Combinators & pseudo-classes */
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#li-gone")));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#li-ok")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#adj-t")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#gen-t")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#not-drop")));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#not-keep")));

    /* Dynamic :checked state invalidates cache and reveals #chk-panel */
    webr_node_slot_t *chk   = find_slot(doc, "#chk");
    webr_node_slot_t *panel = find_slot(doc, "#chk-panel");
    ASSERT_TRUE(!webr_style_is_visible(doc, panel));
    ASSERT_EQ_U64(webr_dom_set_checked(doc, chk, true), WEBR_OK);
    ASSERT_TRUE(webr_style_is_visible(doc, panel));

    ASSERT_TRUE(webr_style_is_pointer_none(doc, find_slot(doc, "#dis-pe")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#empty-yes")));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#empty-no")));

    ASSERT_TRUE(webr_style_is_cursor_pointer(doc, find_slot(doc, "#fl-first")));
    ASSERT_TRUE(!webr_style_is_cursor_pointer(doc, find_slot(doc, "#fl-mid")));
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#fl-mid")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#fl-last")));
    ASSERT_TRUE(!webr_style_is_visible(doc, find_slot(doc, "#attr-word")));

    /* External stylesheet added dynamically */
    static const char ext_css[] = "#li-ok { cursor: pointer; }";
    ASSERT_EQ_U64(webr_style_add_stylesheet(doc, ext_css, sizeof(ext_css) - 1u), WEBR_OK);
    ASSERT_TRUE(webr_style_is_cursor_pointer(doc, find_slot(doc, "#li-ok")));

    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 7. Lexbor CSS Selectors: query_selector & query_selector_all
 * ========================================================================== */

static void test_lexbor_selectors_queries(void) {
    static const char html[] =
        "<html><body>"
        "<section id=\"s1\">"
        "  <button class=\"btn primary\" data-idx=\"1\">B1</button>"
        "  <button class=\"btn\" data-idx=\"2\">B2</button>"
        "</section>"
        "<section id=\"s2\">"
        "  <button class=\"btn\" data-idx=\"3\">B3</button>"
        "  <button class=\"btn\" data-idx=\"4\">B4</button>"
        "</section>"
        "</body></html>";

    webr_document_t *doc = webr_doc_create(50u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, html, sizeof(html) - 1u, NULL), WEBR_OK);

    /* Single match */
    webr_node_id_t id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc, NULL, "button.primary", 14, &id), WEBR_OK);
    webr_node_slot_t *b1 = webr_doc_resolve_id(doc, id);
    ASSERT_TRUE(b1 != NULL && node_text_equals(b1->lxb_node, "B1"));

    /* Not found */
    webr_node_id_t missing = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc, NULL, ".does-not-exist", 15, &missing),
                  WEBR_ERR_NOT_FOUND);
    ASSERT_EQ_U64(missing, WEBR_NODE_ID_NULL);

    /* Syntax error */
    ASSERT_EQ_U64(webr_dom_query_selector(doc, NULL, "div[[[invalid", 13, &missing),
                  WEBR_ERR_INVALID_ARG);

    /* query_selector_all across document */
    webr_node_id_t *ids   = NULL;
    size_t          count = 0;
    ASSERT_EQ_U64(webr_dom_query_selector_all(doc, NULL, "button.btn", 10, &ids, &count, 0),
                  WEBR_OK);
    ASSERT_EQ_U64(count, 4u);
    ASSERT_TRUE(ids != NULL);
    ASSERT_TRUE(node_text_equals(webr_doc_resolve_id(doc, ids[0])->lxb_node, "B1"));
    ASSERT_TRUE(node_text_equals(webr_doc_resolve_id(doc, ids[3])->lxb_node, "B4"));
    free(ids);
    ids = NULL;

    /* Scoped query inside #s2 */
    webr_node_slot_t *s2 = find_slot(doc, "#s2");
    ASSERT_TRUE(s2 != NULL);
    ASSERT_EQ_U64(webr_dom_query_selector_all(doc, s2->lxb_node, "button", 6, &ids, &count, 0),
                  WEBR_OK);
    ASSERT_EQ_U64(count, 2u);
    ASSERT_TRUE(node_text_equals(webr_doc_resolve_id(doc, ids[0])->lxb_node, "B3"));
    ASSERT_TRUE(node_text_equals(webr_doc_resolve_id(doc, ids[1])->lxb_node, "B4"));
    free(ids);
    ids = NULL;

    /* max_results cap */
    ASSERT_EQ_U64(webr_dom_query_selector_all(doc, NULL, "button", 6, &ids, &count, 2u),
                  WEBR_OK);
    ASSERT_EQ_U64(count, 2u);
    free(ids);
    ids = NULL;

    /* 0 matches returns WEBR_OK with count == 0 and NULL ids */
    ASSERT_EQ_U64(webr_dom_query_selector_all(doc, NULL, "article.none", 12, &ids, &count, 0),
                  WEBR_OK);
    ASSERT_EQ_U64(count, 0u);
    ASSERT_TRUE(ids == NULL);

    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 8. Resource Limit / Budget Enforcement Test
 * ========================================================================== */

static void test_budget_limit_enforcement(void) {
    /* Very small document memory limit must fail gracefully with WEBR_ERR_RESOURCE_LIMIT */
    webr_document_t *doc = webr_doc_create(60u, 8192u, NULL);
    ASSERT_TRUE(doc != NULL);

    /* Generate an HTML page with 400 elements to exceed 8 KB slab budget */
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    ASSERT_TRUE(webr_sbuf_append_str(&sb, "<html><body>"));
    for (int i = 0; i < 400; i++) {
        ASSERT_TRUE(webr_sbuf_append_str(&sb, "<div><span>x</span></div>"));
    }
    ASSERT_TRUE(webr_sbuf_append_str(&sb, "</body></html>"));

    webr_status_t st = webr_doc_parse_buffer(doc, sb.data, sb.len, NULL);
    ASSERT_EQ_U64(st, WEBR_ERR_RESOURCE_LIMIT);

    webr_sbuf_free(&sb);
    webr_doc_destroy(doc);

    /* Verify WEBR_STYLE_MAX_SHEET_BYTES (512 KB) clamping: rule past 512 KB is ignored */
    static const char html[] = "<html><body><div id=\"late\">still visible</div></body></html>";
    doc = webr_doc_create(61u, 0, NULL);
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, html, sizeof(html) - 1u, NULL), WEBR_OK);

    size_t pad_len  = WEBR_STYLE_MAX_SHEET_BYTES + 64u;
    char  *huge_css = (char *)malloc(pad_len + 64u);
    ASSERT_TRUE(huge_css != NULL);
    memset(huge_css, ' ', pad_len);
    memcpy(huge_css + pad_len, "#late { display: none; }", 24u);

    ASSERT_EQ_U64(webr_style_add_stylesheet(doc, huge_css, pad_len + 24u), WEBR_OK);
    ASSERT_TRUE(webr_style_is_visible(doc, find_slot(doc, "#late")));

    free(huge_css);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 9. M2 DOM Tree Mutations, DocumentFragment, innerHTML, Serialize & Observer
 * ========================================================================== */

typedef struct test_obs_rec {
    webr_mut_kind_t kind;
    webr_node_id_t  target_id;
    webr_node_id_t  related_id;
    char            attr_name[64];
    bool            has_attr_name;
    char            old_val[128];
    bool            has_old_val;
} test_obs_rec_t;

typedef struct test_obs_log {
    test_obs_rec_t recs[64];
    size_t         count;
} test_obs_log_t;

static void test_observer_sink(webr_document_t *doc, webr_mut_kind_t kind,
                               webr_node_id_t target_id, webr_node_id_t related_id,
                               const char *attr_name, const char *old_val, void *ud) {
    (void)doc;
    test_obs_log_t *log = (test_obs_log_t *)ud;
    if (!log || log->count >= 64u) {
        return;
    }
    test_obs_rec_t *r = &log->recs[log->count++];
    memset(r, 0, sizeof(*r));
    r->kind       = kind;
    r->target_id  = target_id;
    r->related_id = related_id;
    if (attr_name) {
        r->has_attr_name = true;
        (void)snprintf(r->attr_name, sizeof(r->attr_name), "%s", attr_name);
    }
    if (old_val) {
        r->has_old_val = true;
        (void)snprintf(r->old_val, sizeof(r->old_val), "%s", old_val);
    }
}

static lxb_dom_node_t *make_el(webr_document_t *doc, const char *tag) {
    lxb_dom_element_t *el = lxb_dom_document_create_element(
        &doc->lxb_doc->dom_document, (const lxb_char_t *)tag, strlen(tag), NULL);
    return el ? lxb_dom_interface_node(el) : NULL;
}

static lxb_dom_node_t *make_text(webr_document_t *doc, const char *txt) {
    lxb_dom_text_t *tn = lxb_dom_document_create_text_node(
        &doc->lxb_doc->dom_document, (const lxb_char_t *)txt, strlen(txt));
    return tn ? lxb_dom_interface_node(tn) : NULL;
}

static void test_dom_tree_mutations_fragment_and_inner_html(void) {
    static const char html[] =
        "<!DOCTYPE html><html><head id=\"hd\"></head>"
        "<body>"
        "<div id=\"box\"><span id=\"first\">A</span><span id=\"second\">B</span></div>"
        "<div id=\"other\"></div>"
        "<div id=\"styled\" class=\"tog\">Visible</div>"
        "</body></html>";

    webr_document_t *doc = webr_doc_create(70u, 0, "https://example.com/");
    ASSERT_TRUE(doc != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc, html, sizeof(html) - 1u, NULL), WEBR_OK);

    test_obs_log_t log;
    memset(&log, 0, sizeof(log));
    webr_dom_set_observer_cb(doc, test_observer_sink, &log);

    webr_node_slot_t *hd     = find_slot(doc, "#hd");
    webr_node_slot_t *box    = find_slot(doc, "#box");
    webr_node_slot_t *first  = find_slot(doc, "#first");
    webr_node_slot_t *second = find_slot(doc, "#second");
    webr_node_slot_t *other  = find_slot(doc, "#other");
    webr_node_slot_t *styled = find_slot(doc, "#styled");
    ASSERT_TRUE(hd && box && first && second && other && styled);

    webr_node_id_t box_id    = webr_doc_id_for_lxb(doc, box->lxb_node);
    webr_node_id_t first_id  = webr_doc_id_for_lxb(doc, first->lxb_node);
    webr_node_id_t second_id = webr_doc_id_for_lxb(doc, second->lxb_node);
    webr_node_id_t other_id  = webr_doc_id_for_lxb(doc, other->lxb_node);

    /* 1. Observer callback on set_attr / remove_attr / set_text with attr_name & old_val */
    ASSERT_EQ_U64(webr_dom_set_attr(doc, box, "data-k", 6, "v1", 2), WEBR_OK);
    ASSERT_EQ_U64(log.count, 1u);
    ASSERT_EQ_U64(log.recs[0].kind, WEBR_MUT_ATTR);
    ASSERT_EQ_U64(log.recs[0].target_id, box_id);
    ASSERT_TRUE(log.recs[0].has_attr_name);
    ASSERT_STR_EQ(log.recs[0].attr_name, "data-k");
    ASSERT_TRUE(!log.recs[0].has_old_val);

    ASSERT_EQ_U64(webr_dom_set_attr(doc, box, "data-k", 6, "v2", 2), WEBR_OK);
    ASSERT_EQ_U64(log.count, 2u);
    ASSERT_TRUE(log.recs[1].has_old_val);
    ASSERT_STR_EQ(log.recs[1].old_val, "v1");

    ASSERT_EQ_U64(webr_dom_remove_attr(doc, box, "data-k", 6), WEBR_OK);
    ASSERT_EQ_U64(log.count, 3u);
    ASSERT_EQ_U64(log.recs[2].kind, WEBR_MUT_ATTR);
    ASSERT_STR_EQ(log.recs[2].attr_name, "data-k");
    ASSERT_TRUE(log.recs[2].has_old_val);
    ASSERT_STR_EQ(log.recs[2].old_val, "v2");

    ASSERT_EQ_U64(webr_dom_set_text(doc, first, "A1", 2), WEBR_OK);
    ASSERT_EQ_U64(log.count, 4u);
    ASSERT_EQ_U64(log.recs[3].kind, WEBR_MUT_TEXT);
    ASSERT_EQ_U64(log.recs[3].target_id, first_id);
    ASSERT_TRUE(log.recs[3].has_old_val);
    ASSERT_STR_EQ(log.recs[3].old_val, "A");

    /* Text node set_text (character_data path) + >256-byte old_val heap fallback */
    webr_node_slot_t *first_txt = webr_doc_slot_for_lxb(doc, first->lxb_node->first_child);
    ASSERT_TRUE(first_txt != NULL);
    char big_val[320];
    memset(big_val, 'x', sizeof(big_val) - 1u);
    big_val[sizeof(big_val) - 1u] = '\0';
    ASSERT_EQ_U64(webr_dom_set_text(doc, first_txt, big_val, sizeof(big_val) - 1u), WEBR_OK);
    ASSERT_EQ_U64(log.count, 5u);
    ASSERT_EQ_U64(log.recs[4].kind, WEBR_MUT_TEXT);
    ASSERT_TRUE(log.recs[4].has_old_val);
    ASSERT_STR_EQ(log.recs[4].old_val, "A1");

    ASSERT_EQ_U64(webr_dom_set_text(doc, first_txt, "A1", 2), WEBR_OK);
    ASSERT_EQ_U64(log.count, 6u);
    ASSERT_TRUE(log.recs[5].has_old_val);
    ASSERT_EQ_U64(strlen(log.recs[5].old_val), 127u);
    ASSERT_TRUE(log.recs[5].old_val[0] == 'x' && log.recs[5].old_val[126] == 'x');

    /* Also test >256-byte attr old_val heap fallback */
    ASSERT_EQ_U64(webr_dom_set_attr(doc, box, "data-big", 8, big_val, sizeof(big_val) - 1u), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_remove_attr(doc, box, "data-big", 8), WEBR_OK);
    ASSERT_EQ_U64(log.count, 8u);
    ASSERT_STR_EQ(log.recs[7].attr_name, "data-big");
    ASSERT_TRUE(log.recs[7].has_old_val && log.recs[7].old_val[0] == 'x');

    /* 2. append_child: detached subtree -> in-tree creates slots & sets WEBR_NF_IN_TREE */
    lxb_dom_node_t *el_c = make_el(doc, "em");
    lxb_dom_node_t *tx_c = make_text(doc, "C");
    ASSERT_TRUE(el_c && tx_c);
    ASSERT_EQ_U64(webr_dom_append_child(doc, el_c, tx_c), WEBR_OK);
    /* Parent el_c is detached, so neither el_c nor tx_c is in-tree */
    ASSERT_TRUE(webr_doc_slot_for_lxb(doc, el_c) == NULL);
    ASSERT_TRUE(webr_doc_slot_for_lxb(doc, tx_c) == NULL);

    log.count = 0;
    uint64_t de0 = doc->dom_epoch;
    uint32_t se0 = doc->style_epoch;
    ASSERT_EQ_U64(webr_dom_append_child(doc, box->lxb_node, el_c), WEBR_OK);
    ASSERT_EQ_U64(doc->dom_epoch, de0 + 1u);
    ASSERT_TRUE(doc->style_epoch > se0);

    webr_node_slot_t *slot_c  = webr_doc_slot_for_lxb(doc, el_c);
    webr_node_slot_t *slot_tc = webr_doc_slot_for_lxb(doc, tx_c);
    ASSERT_TRUE(slot_c != NULL && slot_tc != NULL);
    ASSERT_TRUE((slot_c->flags & WEBR_NF_IN_TREE) != 0);
    ASSERT_TRUE((slot_tc->flags & WEBR_NF_IN_TREE) != 0);
    webr_node_id_t el_c_id = webr_doc_id_for_lxb(doc, el_c);

    ASSERT_EQ_U64(log.count, 1u);
    ASSERT_EQ_U64(log.recs[0].kind, WEBR_MUT_CHILD_ADD);
    ASSERT_EQ_U64(log.recs[0].target_id, box_id);
    ASSERT_EQ_U64(log.recs[0].related_id, el_c_id);

    /* Appending a plain text node bumps dom_epoch only, not style_epoch */
    lxb_dom_node_t *plain_txt = make_text(doc, "!");
    ASSERT_TRUE(plain_txt != NULL);
    uint64_t de_txt = doc->dom_epoch;
    uint32_t se_txt = doc->style_epoch;
    ASSERT_EQ_U64(webr_dom_append_child(doc, el_c, plain_txt), WEBR_OK);
    ASSERT_EQ_U64(doc->dom_epoch, de_txt + 1u);
    ASSERT_EQ_U64(doc->style_epoch, se_txt);
    ASSERT_TRUE(webr_dom_remove_child(doc, el_c, plain_txt) == WEBR_OK);

    /* Cycle & invalid ref checks */
    ASSERT_EQ_U64(webr_dom_append_child(doc, el_c, box->lxb_node), WEBR_ERR_INVALID_ARG);
    ASSERT_EQ_U64(webr_dom_append_child(doc, el_c, el_c), WEBR_ERR_INVALID_ARG);
    ASSERT_EQ_U64(webr_dom_insert_before(doc, box->lxb_node, el_c, other->lxb_node),
                  WEBR_ERR_NOT_FOUND);

    /* 3. insert_before with regular node, self-ref, and DocumentFragment */
    lxb_dom_node_t *el_mid = make_el(doc, "b");
    ASSERT_TRUE(el_mid != NULL);
    ASSERT_EQ_U64(webr_dom_append_child(doc, el_mid, make_text(doc, "M")), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_insert_before(doc, box->lxb_node, el_mid, second->lxb_node), WEBR_OK);

    /* Self-reference insert_before(box, second, second) preserves order without corruption */
    ASSERT_EQ_U64(webr_dom_insert_before(doc, box->lxb_node, second->lxb_node, second->lxb_node),
                  WEBR_OK);

    /* DocumentFragment with 2 children inserted before el_c */
    lxb_dom_document_fragment_t *frag = lxb_dom_document_create_document_fragment(
        &doc->lxb_doc->dom_document);
    ASSERT_TRUE(frag != NULL);
    lxb_dom_node_t *frag_node = lxb_dom_interface_node(frag);

    /* Empty fragment is a no-op */
    uint64_t de_empty = doc->dom_epoch;
    ASSERT_EQ_U64(webr_dom_insert_before(doc, box->lxb_node, frag_node, el_c), WEBR_OK);
    ASSERT_EQ_U64(doc->dom_epoch, de_empty);

    lxb_dom_node_t *f1 = make_el(doc, "i");
    lxb_dom_node_t *f2 = make_el(doc, "u");
    ASSERT_TRUE(f1 && f2);
    ASSERT_EQ_U64(webr_dom_append_child(doc, f1, make_text(doc, "F1")), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_append_child(doc, f2, make_text(doc, "F2")), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_append_child(doc, frag_node, f1), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_append_child(doc, frag_node, f2), WEBR_OK);
    ASSERT_TRUE(frag_node->first_child == f1);

    log.count = 0;
    ASSERT_EQ_U64(webr_dom_insert_before(doc, box->lxb_node, frag_node, el_c), WEBR_OK);
    ASSERT_TRUE(frag_node->first_child == NULL);
    ASSERT_EQ_U64(log.count, 2u);
    ASSERT_EQ_U64(log.recs[0].kind, WEBR_MUT_CHILD_ADD);
    ASSERT_EQ_U64(log.recs[0].related_id, webr_doc_id_for_lxb(doc, f1));
    ASSERT_EQ_U64(log.recs[1].kind, WEBR_MUT_CHILD_ADD);
    ASSERT_EQ_U64(log.recs[1].related_id, webr_doc_id_for_lxb(doc, f2));
    ASSERT_TRUE((webr_doc_slot_for_lxb(doc, f1)->flags & WEBR_NF_IN_TREE) != 0);
    ASSERT_TRUE((webr_doc_slot_for_lxb(doc, f2)->flags & WEBR_NF_IN_TREE) != 0);

    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    ASSERT_TRUE(webr_dom_serialize_html(box->lxb_node, false, &sb));
    ASSERT_STR_EQ(sb.data,
                  "<span id=\"first\">A1</span><b>M</b><span id=\"second\">B</span>"
                  "<i>F1</i><u>F2</u><em>C</em>");
    webr_sbuf_clear(&sb);
    ASSERT_TRUE(webr_dom_serialize_html(el_c, true, &sb));
    ASSERT_STR_EQ(sb.data, "<em>C</em>");

    /* 4. Detach via remove_child & re-attach stability (slot & gen preserved!) */
    log.count = 0;
    ASSERT_EQ_U64(webr_dom_remove_child(doc, box->lxb_node, el_c), WEBR_OK);
    ASSERT_EQ_U64(log.count, 1u);
    ASSERT_EQ_U64(log.recs[0].kind, WEBR_MUT_CHILD_REM);
    ASSERT_EQ_U64(log.recs[0].target_id, box_id);
    ASSERT_EQ_U64(log.recs[0].related_id, el_c_id);

    /* Removing non-child returns WEBR_ERR_NOT_FOUND */
    ASSERT_EQ_U64(webr_dom_remove_child(doc, box->lxb_node, el_c), WEBR_ERR_NOT_FOUND);

    /* Detached node and descendant retain slab slots & handles, with IN_TREE cleared */
    ASSERT_TRUE(webr_doc_resolve_id(doc, el_c_id) == slot_c);
    ASSERT_TRUE((slot_c->flags & WEBR_NF_IN_TREE) == 0);
    ASSERT_TRUE((slot_tc->flags & WEBR_NF_IN_TREE) == 0);

    /* Re-attach to #other -> same generational ID, IN_TREE restored */
    ASSERT_EQ_U64(webr_dom_append_child(doc, other->lxb_node, el_c), WEBR_OK);
    ASSERT_EQ_U64(webr_doc_id_for_lxb(doc, el_c), el_c_id);
    ASSERT_TRUE((slot_c->flags & WEBR_NF_IN_TREE) != 0);
    ASSERT_TRUE((slot_tc->flags & WEBR_NF_IN_TREE) != 0);

    /* Moving attached node directly from #other back to #box fires REM then ADD */
    log.count = 0;
    ASSERT_EQ_U64(webr_dom_append_child(doc, box->lxb_node, el_c), WEBR_OK);
    ASSERT_EQ_U64(log.count, 2u);
    ASSERT_EQ_U64(log.recs[0].kind, WEBR_MUT_CHILD_REM);
    ASSERT_EQ_U64(log.recs[0].target_id, other_id);
    ASSERT_EQ_U64(log.recs[0].related_id, el_c_id);
    ASSERT_EQ_U64(log.recs[1].kind, WEBR_MUT_CHILD_ADD);
    ASSERT_EQ_U64(log.recs[1].target_id, box_id);
    ASSERT_EQ_U64(log.recs[1].related_id, el_c_id);
    ASSERT_EQ_U64(webr_doc_id_for_lxb(doc, el_c), el_c_id);

    /* 5. replace_child (with single node, fragment, and adjacent sibling) */
    lxb_dom_node_t *rep = make_el(doc, "strong");
    ASSERT_TRUE(rep != NULL);
    ASSERT_EQ_U64(webr_dom_append_child(doc, rep, make_text(doc, "R")), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_replace_child(doc, box->lxb_node, rep, second->lxb_node), WEBR_OK);
    ASSERT_TRUE(webr_doc_resolve_id(doc, second_id) == second);
    ASSERT_TRUE((second->flags & WEBR_NF_IN_TREE) == 0);
    ASSERT_TRUE((webr_doc_slot_for_lxb(doc, rep)->flags & WEBR_NF_IN_TREE) != 0);

    /* Replace f1 with its own next sibling f2 */
    ASSERT_EQ_U64(webr_dom_replace_child(doc, box->lxb_node, f2, f1), WEBR_OK);
    webr_sbuf_clear(&sb);
    ASSERT_TRUE(webr_dom_serialize_html(box->lxb_node, false, &sb));
    ASSERT_STR_EQ(sb.data,
                  "<span id=\"first\">A1</span><b>M</b><strong>R</strong><u>F2</u><em>C</em>");

    /* Replace rep with DocumentFragment */
    lxb_dom_node_t *rf1 = make_el(doc, "q");
    ASSERT_TRUE(rf1 != NULL);
    ASSERT_EQ_U64(webr_dom_append_child(doc, rf1, make_text(doc, "Q")), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_append_child(doc, frag_node, rf1), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_replace_child(doc, box->lxb_node, frag_node, rep), WEBR_OK);
    ASSERT_TRUE(frag_node->first_child == NULL);
    webr_sbuf_clear(&sb);
    ASSERT_TRUE(webr_dom_serialize_html(box->lxb_node, false, &sb));
    ASSERT_STR_EQ(sb.data,
                  "<span id=\"first\">A1</span><b>M</b><q>Q</q><u>F2</u><em>C</em>");

    /* 6. Dynamic <style> insertion & removal updates Min-Style visibility */
    ASSERT_TRUE(webr_style_is_visible(doc, styled));
    lxb_dom_node_t *st_node = make_el(doc, "style");
    ASSERT_TRUE(st_node != NULL);
    ASSERT_EQ_U64(webr_dom_append_child(doc, st_node, make_text(doc, ".tog { display: none; }")),
                  WEBR_OK);
    ASSERT_EQ_U64(webr_dom_append_child(doc, hd->lxb_node, st_node), WEBR_OK);
    ASSERT_TRUE(!webr_style_is_visible(doc, styled));

    ASSERT_EQ_U64(webr_dom_remove_child(doc, hd->lxb_node, st_node), WEBR_OK);
    ASSERT_TRUE(webr_style_is_visible(doc, styled));

    /* Re-attach <style> nested inside a wrapper <div> */
    lxb_dom_node_t *wrap = make_el(doc, "div");
    ASSERT_TRUE(wrap != NULL);
    ASSERT_EQ_U64(webr_dom_append_child(doc, wrap, st_node), WEBR_OK);
    ASSERT_EQ_U64(webr_dom_append_child(doc, other->lxb_node, wrap), WEBR_OK);
    ASSERT_TRUE(!webr_style_is_visible(doc, styled));
    ASSERT_EQ_U64(webr_dom_remove_child(doc, other->lxb_node, wrap), WEBR_OK);
    ASSERT_TRUE(webr_style_is_visible(doc, styled));

    /* 7. set_inner_html & serialize_html (including injected <style> and onclick) */
    static const char new_inner[] =
        "<p id=\"p1\">Hello</p><button id=\"b1\" onclick=\"run()\">Go</button>"
        "<style>.tog { display: none; }</style>";
    log.count = 0;
    ASSERT_EQ_U64(webr_dom_set_inner_html(doc, lxb_dom_interface_element(other->lxb_node),
                                          new_inner, sizeof(new_inner) - 1u),
                  WEBR_OK);
    ASSERT_EQ_U64(log.count, 3u);
    ASSERT_EQ_U64(log.recs[0].kind, WEBR_MUT_CHILD_ADD);
    ASSERT_TRUE(!webr_style_is_visible(doc, styled));

    webr_node_slot_t *p1 = find_slot(doc, "#p1");
    webr_node_slot_t *b1 = find_slot(doc, "#b1");
    ASSERT_TRUE(p1 && (p1->flags & WEBR_NF_IN_TREE) != 0);
    ASSERT_TRUE(b1 && (b1->flags & WEBR_NF_IN_TREE) != 0);
    ASSERT_TRUE((b1->flags & WEBR_NF_HAS_CLICK_LISTENER) != 0);

    webr_sbuf_clear(&sb);
    ASSERT_TRUE(webr_dom_serialize_html(other->lxb_node, false, &sb));
    ASSERT_STR_EQ(sb.data, new_inner);
    webr_sbuf_clear(&sb);
    ASSERT_TRUE(webr_dom_serialize_html(other->lxb_node, true, &sb));
    ASSERT_STR_EQ(sb.data,
                  "<div id=\"other\"><p id=\"p1\">Hello</p>"
                  "<button id=\"b1\" onclick=\"run()\">Go</button>"
                  "<style>.tog { display: none; }</style></div>");

    /* Clearing via innerHTML = "" removes children, drops <style>, preserves detached slots */
    webr_node_id_t p1_id = webr_doc_id_for_lxb(doc, p1->lxb_node);
    log.count = 0;
    ASSERT_EQ_U64(webr_dom_set_inner_html(doc, lxb_dom_interface_element(other->lxb_node), "", 0u),
                  WEBR_OK);
    ASSERT_EQ_U64(log.count, 3u);
    ASSERT_EQ_U64(log.recs[0].kind, WEBR_MUT_CHILD_REM);
    ASSERT_TRUE(webr_doc_resolve_id(doc, p1_id) == p1);
    ASSERT_TRUE((p1->flags & WEBR_NF_IN_TREE) == 0);
    ASSERT_TRUE(webr_style_is_visible(doc, styled));

    webr_sbuf_clear(&sb);
    ASSERT_TRUE(webr_dom_serialize_html(other->lxb_node, false, &sb));
    ASSERT_EQ_U64(sb.len, 0u);
    ASSERT_STR_EQ(sb.data, "");

    /* 8. Direct webr_dom_set_subtree_in_tree & document node counts as in-tree */
    lxb_dom_node_t *sub_root  = make_el(doc, "section");
    lxb_dom_node_t *sub_child = make_el(doc, "article");
    ASSERT_TRUE(sub_root && sub_child);
    lxb_dom_node_insert_child(sub_root, sub_child);
    ASSERT_TRUE(webr_doc_slot_for_lxb(doc, sub_root) == NULL);
    webr_dom_set_subtree_in_tree(doc, sub_root, true);
    webr_node_slot_t *sr_slot = webr_doc_slot_for_lxb(doc, sub_root);
    webr_node_slot_t *sc_slot = webr_doc_slot_for_lxb(doc, sub_child);
    ASSERT_TRUE(sr_slot && (sr_slot->flags & WEBR_NF_IN_TREE) != 0);
    ASSERT_TRUE(sc_slot && (sc_slot->flags & WEBR_NF_IN_TREE) != 0);
    webr_dom_set_subtree_in_tree(doc, sub_root, false);
    ASSERT_TRUE((sr_slot->flags & WEBR_NF_IN_TREE) == 0);
    ASSERT_TRUE((sc_slot->flags & WEBR_NF_IN_TREE) == 0);

    /* Unsetting observer_cb stops firing callbacks */
    webr_dom_set_observer_cb(doc, NULL, NULL);
    log.count = 0;
    ASSERT_EQ_U64(webr_dom_set_attr(doc, box, "data-z", 6, "9", 1), WEBR_OK);
    ASSERT_EQ_U64(log.count, 0u);

    /* Document node itself counts as in-tree on a fresh document */
    webr_document_t *fresh = webr_doc_create(71u, 0, NULL);
    ASSERT_TRUE(fresh != NULL);
    lxb_dom_node_t *root_html = make_el(fresh, "html");
    ASSERT_TRUE(root_html != NULL);
    ASSERT_EQ_U64(webr_dom_append_child(fresh, lxb_dom_interface_node(fresh->lxb_doc), root_html),
                  WEBR_OK);
    webr_node_slot_t *rh_slot = webr_doc_slot_for_lxb(fresh, root_html);
    ASSERT_TRUE(rh_slot != NULL && (rh_slot->flags & WEBR_NF_IN_TREE) != 0);

    webr_doc_destroy(fresh);
    webr_sbuf_free(&sb);
    webr_doc_destroy(doc);
}

int main(void) {
    RUN_TEST(test_streaming_parse_7byte_chunks);
    RUN_TEST(test_charset_gb18030_meta_and_streaming);
    RUN_TEST(test_charset_shift_jis_euc_kr_bom_and_fallback);
    RUN_TEST(test_generational_handles);
    RUN_TEST(test_form_state_reset_and_helpers);
    RUN_TEST(test_mutation_journal_and_epochs);
    RUN_TEST(test_minstyle_7_properties_and_cascade);
    RUN_TEST(test_lexbor_selectors_queries);
    RUN_TEST(test_budget_limit_enforcement);
    RUN_TEST(test_dom_tree_mutations_fragment_and_inner_html);

    printf("========================================\n");
    printf("WebR M1+M2 DOM & Min-Style tests: %d run, %d failed\n", g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
