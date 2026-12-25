#include "webr/webr.h"
#include "base/webr_base.h"
#include "dom/webr_dom.h"
#include "net/webr_net.h"
#include "semantic/webr_semantic.h"
#include "action/webr_action.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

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
            fflush(stdout);                                                          \
        }                                                                            \
    } while (0)

/* Local cleanup helpers so test_semantic links cleanly both standalone and with libwebr */
static void test_snap_free(webr_snapshot_t *snap) {
    if (!snap) {
        return;
    }
    if (snap->nodes) {
        webr_budget_free(&snap->budget, snap->nodes, snap->node_cap * sizeof(webr_agent_node_t));
    }
    webr_arena_destroy(&snap->arena);
    free(snap);
}

static void test_buf_free(webr_buf_t *buf) {
    if (!buf) {
        return;
    }
    free(buf->data);
    buf->data = NULL;
    buf->len  = 0;
}

static webr_document_t *parse_test_doc(const char *html, const char *base_url) {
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

static webr_node_slot_t *query_slot(webr_document_t *doc, const char *sel) {
    webr_node_id_t nid = WEBR_NODE_ID_NULL;
    if (webr_dom_query_selector(doc, NULL, sel, strlen(sel), &nid) != WEBR_OK) {
        return NULL;
    }
    return webr_doc_resolve_id(doc, nid);
}

static const webr_agent_node_t *find_snap_node(const webr_snapshot_t *snap,
                                               webr_role_t role, const char *name_substr) {
    for (size_t i = 0; i < snap->node_count; i++) {
        const webr_agent_node_t *n = &snap->nodes[i];
        if (n->role != role) {
            continue;
        }
        if (!name_substr) {
            return n;
        }
        if (n->name.ptr && strstr(n->name.ptr, name_substr) != NULL) {
            return n;
        }
        if (n->text.ptr && strstr(n->text.ptr, name_substr) != NULL) {
            return n;
        }
    }
    return NULL;
}

/* ==========================================================================
 * 1. AccName 1.2 Priority Order, Cycle Guard & Role Conversions
 * ========================================================================== */

static void test_accname_priority_and_roles(void) {
    /* Role string round-trips */
    webr_role_t r = WEBR_ROLE_DOCUMENT;
    ASSERT_STR_EQ(webr_role_to_str(WEBR_ROLE_BUTTON), "button");
    ASSERT_STR_EQ(webr_role_to_str(WEBR_ROLE_GENERIC_INTERACTIVE), "generic_interactive");
    ASSERT_TRUE(webr_role_from_str("BUTTON", 6u, &r) && r == WEBR_ROLE_BUTTON);
    ASSERT_TRUE(webr_role_from_str(" alertdialog ", 13u, &r) && r == WEBR_ROLE_DIALOG);
    ASSERT_TRUE(!webr_role_from_str("presentation", 12u, &r));
    ASSERT_TRUE(!webr_role_from_str("none", 4u, &r));

    static const char html[] =
        "<!DOCTYPE html><html><head><style>.gone { display: none; }</style></head><body>"
        "<span id=\"lbl1\" class=\"gone\">Hidden   Prefix</span>"
        "<span id=\"lbl2\">Suffix</span>"
        "<label for=\"f1\">ForLabel</label>"
        "<input id=\"f1\" aria-labelledby=\"lbl1 lbl2\" aria-label=\"AriaLabel\" placeholder=\"PH\" title=\"T\">"
        "<label for=\"f2\">ForLabel2</label>"
        "<input id=\"f2\" aria-label=\"  Aria   Wins  \" placeholder=\"PH2\" title=\"T2\">"
        "<label for=\"f3\">Native   For   Label</label>"
        "<input id=\"f3\" placeholder=\"PH3\" title=\"T3\">"
        "<label>Wrapping Label <input id=\"f4\" value=\"ignored\" placeholder=\"PH4\"></label>"
        "<input id=\"f5\" placeholder=\"Placeholder Wins\" title=\"Title5\">"
        "<input id=\"f6\" title=\"Title Fallback\">"
        "<button id=\"b1\">  Submit  <span>Order</span> </button>"
        "<img id=\"im1\" alt=\"Hero Banner\">"
        "<fieldset id=\"fs1\"><legend>Shipping Address</legend><input></fieldset>"
        "<table id=\"tb1\"><caption>Pricing Table</caption><tr><th>Plan</th></tr></table>"
        "<div id=\"cycA\" role=\"button\" aria-labelledby=\"cycB\">CycleA</div>"
        "<div id=\"cycB\" role=\"button\" aria-labelledby=\"cycA\">CycleB</div>"
        "</body></html>";

    webr_document_t *doc = parse_test_doc(html, "https://example.com/");
    ASSERT_TRUE(doc != NULL);

    webr_sbuf_t name;
    webr_sbuf_init(&name, NULL);

    /* 1. aria-labelledby > aria-label (even when target is display:none!) */
    webr_node_slot_t *s1 = query_slot(doc, "#f1");
    ASSERT_TRUE(s1 != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, s1, &name));
    ASSERT_STR_EQ(name.data, "Hidden Prefix Suffix");

    /* 2. aria-label > <label for> */
    webr_node_slot_t *s2 = query_slot(doc, "#f2");
    ASSERT_TRUE(s2 != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, s2, &name));
    ASSERT_STR_EQ(name.data, "Aria Wins");

    /* 3. <label for> > placeholder */
    webr_node_slot_t *s3 = query_slot(doc, "#f3");
    ASSERT_TRUE(s3 != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, s3, &name));
    ASSERT_STR_EQ(name.data, "Native For Label");

    /* 3b. Wrapping ancestor <label> (excluding embedded control) */
    webr_node_slot_t *s4 = query_slot(doc, "#f4");
    ASSERT_TRUE(s4 != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, s4, &name));
    ASSERT_STR_EQ(name.data, "Wrapping Label");

    /* 4a. placeholder > title */
    webr_node_slot_t *s5 = query_slot(doc, "#f5");
    ASSERT_TRUE(s5 != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, s5, &name));
    ASSERT_STR_EQ(name.data, "Placeholder Wins");

    /* 4b. title fallback */
    webr_node_slot_t *s6 = query_slot(doc, "#f6");
    ASSERT_TRUE(s6 != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, s6, &name));
    ASSERT_STR_EQ(name.data, "Title Fallback");

    /* 5. Visible subtree text concatenation */
    webr_node_slot_t *sb1 = query_slot(doc, "#b1");
    ASSERT_TRUE(sb1 != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, sb1, &name));
    ASSERT_STR_EQ(name.data, "Submit Order");

    /* Native <img> alt, <fieldset> <legend>, <table> <caption> */
    ASSERT_TRUE(webr_accname_compute(doc, query_slot(doc, "#im1"), &name));
    ASSERT_STR_EQ(name.data, "Hero Banner");

    ASSERT_TRUE(webr_accname_compute(doc, query_slot(doc, "#fs1"), &name));
    ASSERT_STR_EQ(name.data, "Shipping Address");

    ASSERT_TRUE(webr_accname_compute(doc, query_slot(doc, "#tb1"), &name));
    ASSERT_STR_EQ(name.data, "Pricing Table");

    /* Cycle guard does not loop forever and produces text cleanly */
    webr_node_slot_t *scyc = query_slot(doc, "#cycA");
    ASSERT_TRUE(scyc != NULL);
    ASSERT_TRUE(webr_accname_compute(doc, scyc, &name));
    ASSERT_STR_EQ(name.data, "CycleB");

    webr_sbuf_free(&name);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 2. Semantic Folding, Visibility Recovery, Interactive Divs & Masking
 * ========================================================================== */

static void test_apir_folding_visibility_interactive_and_masking(void) {
    static const char html[] =
        "<!DOCTYPE html><html lang=\"en\"><head>"
        "<title>  Shop   Home  </title>"
        "<link rel=\"canonical\" href=\"/products/42\">"
        "<style>"
        ".dn { display: none; }"
        ".vh { visibility: hidden; }"
        ".vv { visibility: visible; }"
        ".ptr { cursor: pointer; }"
        "</style>"
        "</head><body>"
        "<nav><a href=\"/cart\">Cart</a></nav>"
        "<main>"
        "  <div><div><section><span>Hello </span><b>World</b></section></div></div>"
        "  <div class=\"dn\"><button>Never Shown</button><span class=\"vv\">Still Pruned</span></div>"
        "  <div hidden>Attr Hidden</div>"
        "  <div aria-hidden=\"true\">Aria Hidden</div>"
        "  <div class=\"vh\">"
        "    Hidden Parent Text"
        "    <button class=\"vv\">Recovered Button</button>"
        "    <span class=\"vv\">Recovered Text</span>"
        "  </div>"
        "  <div id=\"clickdiv\" onclick=\"go()\">Clickable Div</div>"
        "  <div id=\"ptrdiv\" class=\"ptr\">Pointer Card</div>"
        "  <div id=\"flagdiv\">Listener Div</div>"
        "  <input id=\"pw\" type=\"password\" placeholder=\"Secret\" value=\"hunter2\">"
        "</main>"
        "<footer>Footer Info</footer>"
        "</body></html>";

    webr_document_t *doc = parse_test_doc(html, "https://shop.example.com/index.html");
    ASSERT_TRUE(doc != NULL);

    /* Simulate JS addEventListener("click", ...) flag on #flagdiv */
    webr_node_slot_t *flag_slot = query_slot(doc, "#flagdiv");
    ASSERT_TRUE(flag_slot != NULL);
    flag_slot->flags |= WEBR_NF_HAS_CLICK_LISTENER;

    webr_snapshot_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.mode                    = "full";
    opts.max_nodes               = 512u;
    opts.max_text_chars          = 16000u;
    opts.include_forms           = true;
    opts.include_structured_data = true;

    webr_snapshot_t *snap = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://shop.example.com/index.html",
                                  200, 0, &opts, &snap), WEBR_OK);
    ASSERT_TRUE(snap != NULL);
    ASSERT_STR_EQ(snap->title, "Shop Home");
    ASSERT_STR_EQ(snap->lang, "en");
    ASSERT_STR_EQ(snap->canonical_url, "https://shop.example.com/products/42");

    /* Link href resolved against page_url */
    const webr_agent_node_t *link = find_snap_node(snap, WEBR_ROLE_LINK, "Cart");
    ASSERT_TRUE(link != NULL);
    ASSERT_STR_EQ(link->value.ptr, "https://shop.example.com/cart");

    /* Adjacent text merged across flattened div/section/span/b wrappers */
    const webr_agent_node_t *merged = find_snap_node(snap, WEBR_ROLE_TEXT, "Hello World");
    ASSERT_TRUE(merged != NULL);
    ASSERT_STR_EQ(merged->text.ptr, "Hello World");

    /* Visibility recovery: visibility:hidden parent skipped, visibility:visible child recovered */
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_BUTTON, "Recovered Button") != NULL);
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_TEXT, "Recovered Text") != NULL);
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_TEXT, "Hidden Parent Text") == NULL);

    /* display:none / [hidden] / aria-hidden pruned completely */
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_BUTTON, "Never Shown") == NULL);
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_TEXT, "Still Pruned") == NULL);
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_TEXT, "Attr Hidden") == NULL);
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_TEXT, "Aria Hidden") == NULL);

    /* Clickable generic containers MUST NOT be collapsed */
    const webr_agent_node_t *cdiv = find_snap_node(snap, WEBR_ROLE_GENERIC_INTERACTIVE, "Clickable Div");
    ASSERT_TRUE(cdiv != NULL);
    ASSERT_TRUE((cdiv->actions & WEBR_ACT_CLICK) != 0);

    const webr_agent_node_t *pdiv = find_snap_node(snap, WEBR_ROLE_GENERIC_INTERACTIVE, "Pointer Card");
    ASSERT_TRUE(pdiv != NULL);
    ASSERT_TRUE((pdiv->actions & WEBR_ACT_CLICK) != 0);

    const webr_agent_node_t *fdiv = find_snap_node(snap, WEBR_ROLE_GENERIC_INTERACTIVE, "Listener Div");
    ASSERT_TRUE(fdiv != NULL);
    ASSERT_TRUE((fdiv->actions & WEBR_ACT_CLICK) != 0);

    /* Password field masked in Track A and Track B */
    const webr_agent_node_t *pw = find_snap_node(snap, WEBR_ROLE_PASSWORD, "Secret");
    ASSERT_TRUE(pw != NULL);
    ASSERT_TRUE(pw->is_password);
    ASSERT_TRUE(pw->value.ptr == NULL && pw->value.len == 0);

    webr_buf_t json = { NULL, 0 };
    ASSERT_EQ_U64(webr_apir_serialize_json(snap, &json), WEBR_OK);
    ASSERT_TRUE(json.data != NULL);
    ASSERT_TRUE(strstr(json.data, "\"apir_version\":\"1.0\"") != NULL);
    ASSERT_TRUE(strstr(json.data, "\"masked\":true") != NULL);
    ASSERT_TRUE(strstr(json.data, "hunter2") == NULL);
    ASSERT_TRUE(strstr(json.data, "Never Shown") == NULL);
    ASSERT_TRUE(strstr(json.data, "Recovered Button") != NULL);
    test_buf_free(&json);

    /* Test since_epoch unchanged fast-path */
    webr_snapshot_opts_t delta_opts = opts;
    delta_opts.since_epoch          = doc->dom_epoch;
    webr_snapshot_t *unch_snap      = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://shop.example.com/index.html",
                                  200, 0, &delta_opts, &unch_snap), WEBR_OK);
    ASSERT_TRUE(unch_snap != NULL && unch_snap->unchanged);
    ASSERT_EQ_U64(unch_snap->dom_epoch, doc->dom_epoch);
    ASSERT_EQ_U64(webr_apir_serialize_json(unch_snap, &json), WEBR_OK);
    ASSERT_TRUE(strstr(json.data, "\"unchanged\":true") != NULL);
    test_buf_free(&json);
    test_snap_free(unch_snap);

    /* Test interactive_only mode */
    webr_snapshot_opts_t io_opts = opts;
    io_opts.mode                 = "interactive_only";
    webr_snapshot_t *io_snap     = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://shop.example.com/index.html",
                                  200, 0, &io_opts, &io_snap), WEBR_OK);
    ASSERT_TRUE(find_snap_node(io_snap, WEBR_ROLE_TEXT, NULL) == NULL);
    ASSERT_TRUE(find_snap_node(io_snap, WEBR_ROLE_LINK, "Cart") != NULL);
    ASSERT_TRUE(find_snap_node(io_snap, WEBR_ROLE_GENERIC_INTERACTIVE, "Clickable Div") != NULL);
    test_snap_free(io_snap);

    /* Test reader mode omits nav/footer */
    webr_snapshot_opts_t rd_opts = opts;
    rd_opts.mode                 = "reader";
    webr_snapshot_t *rd_snap     = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://shop.example.com/index.html",
                                  200, 0, &rd_opts, &rd_snap), WEBR_OK);
    ASSERT_TRUE(find_snap_node(rd_snap, WEBR_ROLE_TEXT, "Hello World") != NULL);
    ASSERT_TRUE(find_snap_node(rd_snap, WEBR_ROLE_TEXT, "Footer Info") == NULL);
    test_snap_free(rd_snap);

    /* Test max_nodes truncation accounting */
    webr_snapshot_opts_t tiny_opts = opts;
    tiny_opts.max_nodes            = 3u;
    webr_snapshot_t *tiny_snap     = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://shop.example.com/index.html",
                                  200, 0, &tiny_opts, &tiny_snap), WEBR_OK);
    ASSERT_EQ_U64(tiny_snap->node_count, 3u);
    ASSERT_TRUE(tiny_snap->truncated);
    ASSERT_TRUE(tiny_snap->omitted_nodes > 0);
    test_snap_free(tiny_snap);

    /* Test ref string parser & lookup */
    uint32_t parsed_ref = 0;
    ASSERT_TRUE(webr_parse_ref_str("n42", &parsed_ref) && parsed_ref == 42u);
    ASSERT_TRUE(!webr_parse_ref_str("n0", &parsed_ref));
    ASSERT_TRUE(!webr_parse_ref_str("42", &parsed_ref));
    ASSERT_TRUE(!webr_parse_ref_str("n12x", &parsed_ref));
    ASSERT_EQ_U64(webr_snapshot_find_by_ref(snap, 1u), 0u);
    ASSERT_EQ_U64(webr_snapshot_find_by_ref(snap, 9999u), SIZE_MAX);

    test_snap_free(snap);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 3. Forms Extractor & Structured Data Extractor
 * ========================================================================== */

static void test_extractors_forms_and_structured_data(void) {
    static const char html[] =
        "<!DOCTYPE html><html><head>"
        "<link rel=\"canonical\" href=\"/items/99\">"
        "<link rel=\"next\" href=\"/items?page=2\">"
        "<link rel=\"alternate\" type=\"application/rss+xml\" href=\"/feed.xml\" title=\"RSS\">"
        "<meta property=\"og:title\" content=\"Super Keyboard\">"
        "<meta property=\"og:type\" content=\"product\">"
        "<meta name=\"twitter:card\" content=\"summary_large_image\">"
        "<script type=\"application/ld+json\">"
        "{\"@context\":\"https://schema.org\",\"@type\":\"Product\",\"name\":\"Super Keyboard\"}"
        "</script>"
        "<script type=\"application/ld+json\">{invalid json</script>"
        "<script id=\"__NEXT_DATA__\" type=\"application/json\">"
        "{\"page\":\"/items/[id]\",\"props\":{\"pageProps\":{\"product\":1,\"apiSecret\":\"DO_NOT_LEAK_TOKEN\"}}}"
        "</script>"
        "</head><body>"
        "<form id=\"checkout\" action=\"/cart/add\" method=\"post\">"
        "  <input type=\"hidden\" name=\"_csrf\" value=\"SECRET_CSRF_987654\">"
        "  <input type=\"text\" name=\"user\" value=\"alice\" required>"
        "  <input type=\"password\" name=\"pass\" value=\"MY_SECRET_PASS\">"
        "  <button type=\"submit\">Buy</button>"
        "</form>"
        "<input type=\"text\" form=\"checkout\" name=\"coupon\" value=\"SAVE10\">"
        "</body></html>";

    webr_document_t *doc = parse_test_doc(html, "https://shop.example.com/items/99");
    ASSERT_TRUE(doc != NULL);

    webr_snapshot_t *snap = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://shop.example.com/items/99",
                                  200, 0, NULL, &snap), WEBR_OK);
    ASSERT_TRUE(snap != NULL);
    ASSERT_TRUE(snap->forms_json != NULL);
    ASSERT_TRUE(snap->structured_json != NULL);

    /* Forms assertions */
    ASSERT_TRUE(strstr(snap->forms_json, "https://shop.example.com/cart/add") != NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "\"method\":\"POST\"") != NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "\"name\":\"_csrf\"") != NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "\"present\":true") != NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "SECRET_CSRF_987654") == NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "\"masked\":true") != NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "MY_SECRET_PASS") == NULL);
    /* External [form="checkout"] field included */
    ASSERT_TRUE(strstr(snap->forms_json, "\"name\":\"coupon\"") != NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "\"value\":\"SAVE10\"") != NULL);
    ASSERT_TRUE(strstr(snap->forms_json, "\"submit_ref\":\"n") != NULL);

    /* Structured data assertions */
    yyjson_doc *sdoc = yyjson_read(snap->structured_json, strlen(snap->structured_json), 0);
    ASSERT_TRUE(sdoc != NULL);
    yyjson_val *sroot = yyjson_doc_get_root(sdoc);

    yyjson_val *ld_arr = yyjson_obj_get(sroot, "json_ld");
    ASSERT_TRUE(ld_arr && yyjson_arr_size(ld_arr) == 1u);
    yyjson_val *ld0 = yyjson_arr_get_first(ld_arr);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(ld0, "name")), "Super Keyboard");

    yyjson_val *og = yyjson_obj_get(sroot, "open_graph");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(og, "title")), "Super Keyboard");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(og, "type")), "product");

    yyjson_val *tw = yyjson_obj_get(sroot, "twitter");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(tw, "card")), "summary_large_image");

    yyjson_val *links = yyjson_obj_get(sroot, "links");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(links, "canonical")),
                  "https://shop.example.com/items/99");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(links, "next")),
                  "https://shop.example.com/items?page=2");

    /* __NEXT_DATA__ strictly read-only key summary — never raw values! */
    ASSERT_TRUE(strstr(snap->structured_json, "__NEXT_DATA__") != NULL);
    ASSERT_TRUE(strstr(snap->structured_json, "page_props_keys") != NULL);
    ASSERT_TRUE(strstr(snap->structured_json, "DO_NOT_LEAK_TOKEN") == NULL);

    yyjson_doc_free(sdoc);
    test_snap_free(snap);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 4. Feed Parser: RSS 2.0, Atom & Sitemap XML
 * ========================================================================== */

static void test_feed_parsers_rss_atom_sitemap(void) {
    /* RSS 2.0 */
    static const char rss_xml[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<rss version=\"2.0\"><channel>"
        "<title>Tech &amp; News</title>"
        "<link>https://news.example.com</link>"
        "<item>"
        "  <title><![CDATA[WebR <v1.0> Released]]></title>"
        "  <link>https://news.example.com/p1</link>"
        "  <description>Fast &amp; small</description>"
        "  <pubDate>Mon, 01 Jan 2026 00:00:00 GMT</pubDate>"
        "  <guid>guid-1</guid>"
        "</item>"
        "</channel></rss>";

    webr_snapshot_t *rss_snap = NULL;
    ASSERT_EQ_U64(webr_apir_build_feed(rss_xml, sizeof(rss_xml) - 1u,
                                       "https://news.example.com/rss.xml", 200, &rss_snap), WEBR_OK);
    ASSERT_TRUE(rss_snap != NULL && rss_snap->is_feed && rss_snap->feed_json != NULL);
    ASSERT_STR_EQ(rss_snap->title, "Tech & News");

    webr_buf_t rss_out = { NULL, 0 };
    ASSERT_EQ_U64(webr_apir_serialize_json(rss_snap, &rss_out), WEBR_OK);
    ASSERT_TRUE(strstr(rss_out.data, "\"format\":\"rss\"") != NULL);
    ASSERT_TRUE(strstr(rss_out.data, "WebR <v1.0> Released") != NULL);
    ASSERT_TRUE(strstr(rss_out.data, "Fast & small") != NULL);
    ASSERT_TRUE(strstr(rss_out.data, "guid-1") != NULL);
    test_buf_free(&rss_out);
    test_snap_free(rss_snap);

    /* Atom */
    static const char atom_xml[] =
        "<?xml version=\"1.0\"?>"
        "<feed xmlns=\"http://www.w3.org/2005/Atom\">"
        "<title>Atom Feed</title>"
        "<link href=\"https://blog.example.com\" rel=\"alternate\"/>"
        "<entry>"
        "  <title>Post &#35;1</title>"
        "  <link rel=\"alternate\" href=\"https://blog.example.com/post-1\"/>"
        "  <summary>Short summary</summary>"
        "  <updated>2026-02-01T10:00:00Z</updated>"
        "  <id>urn:uuid:1111</id>"
        "</entry>"
        "</feed>";

    webr_snapshot_t *atom_snap = NULL;
    ASSERT_EQ_U64(webr_apir_build_feed(atom_xml, sizeof(atom_xml) - 1u,
                                       "https://blog.example.com/atom.xml", 200, &atom_snap), WEBR_OK);
    ASSERT_TRUE(atom_snap != NULL && atom_snap->is_feed);
    ASSERT_TRUE(strstr(atom_snap->feed_json, "\"format\":\"atom\"") != NULL);
    ASSERT_TRUE(strstr(atom_snap->feed_json, "Post #1") != NULL);
    ASSERT_TRUE(strstr(atom_snap->feed_json, "https://blog.example.com/post-1") != NULL);
    test_snap_free(atom_snap);

    /* Sitemap XML */
    static const char sm_xml[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">"
        "  <url>"
        "    <loc>https://shop.example.com/p1</loc>"
        "    <lastmod>2026-03-01</lastmod>"
        "    <changefreq>daily</changefreq>"
        "    <priority>0.9</priority>"
        "  </url>"
        "</urlset>";

    webr_snapshot_t *sm_snap = NULL;
    ASSERT_EQ_U64(webr_apir_build_feed(sm_xml, sizeof(sm_xml) - 1u,
                                       "https://shop.example.com/sitemap.xml", 200, &sm_snap), WEBR_OK);
    ASSERT_TRUE(sm_snap != NULL && sm_snap->is_feed);
    ASSERT_TRUE(strstr(sm_snap->feed_json, "\"format\":\"sitemap\"") != NULL);
    ASSERT_TRUE(strstr(sm_snap->feed_json, "https://shop.example.com/p1") != NULL);
    ASSERT_TRUE(strstr(sm_snap->feed_json, "\"priority\":\"0.9\"") != NULL);
    test_snap_free(sm_snap);
}

/* ==========================================================================
 * 5. Locator (ref, semantic, ambiguous, stale, CSS selector) & Actionability
 * ========================================================================== */

static void test_locator_and_actionability(void) {
    static const char html[] =
        "<!DOCTYPE html><html><head><style>"
        ".hid { display: none; }"
        ".pn { pointer-events: none; }"
        "</style></head><body>"
        "<main>"
        "  <section aria-label=\"Card A\">"
        "    <button id=\"b1\">Add to Cart</button>"
        "  </section>"
        "  <section aria-label=\"Card B\">"
        "    <button id=\"b2\">Add to Cart</button>"
        "  </section>"
        "  <button id=\"b_hid\" class=\"hid\">Hidden Btn</button>"
        "  <button id=\"b_pn\" class=\"pn\">No Pointer</button>"
        "  <button id=\"b_dis\" disabled>Disabled Btn</button>"
        "  <div inert><button id=\"b_inert\">Inert Btn</button></div>"
        "</main>"
        "</body></html>";

    webr_document_t *doc = parse_test_doc(html, "https://shop.example.com/");
    ASSERT_TRUE(doc != NULL);

    webr_snapshot_t *snap = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://shop.example.com/", 200, 0, NULL, &snap), WEBR_OK);
    ASSERT_TRUE(snap != NULL);

    webr_err_state_t err;
    webr_err_init(&err);

    /* Ambiguous semantic locator without nth => WEBR_ERR_AMBIGUOUS_TARGET with detail_json */
    webr_locator_t amb;
    memset(&amb, 0, sizeof(amb));
    amb.kind     = WEBR_LOC_SEMANTIC;
    amb.role     = WEBR_ROLE_BUTTON;
    amb.has_role = true;
    amb.name     = "add to cart";
    amb.name_len = strlen("add to cart");
    amb.exact    = false;
    amb.nth      = -1;

    webr_node_id_t out_id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_locator_resolve(doc, snap, &amb, &out_id, &err), WEBR_ERR_AMBIGUOUS_TARGET);
    ASSERT_TRUE(webr_err_get(&err)->detail_json != NULL);
    ASSERT_TRUE(strstr(webr_err_get(&err)->detail_json, "\"candidates\"") != NULL);

    /* Disambiguate with nth = 1 => resolves to #b2 */
    amb.nth = 1;
    ASSERT_EQ_U64(webr_locator_resolve(doc, snap, &amb, &out_id, &err), WEBR_OK);
    webr_node_slot_t *b2_slot = query_slot(doc, "#b2");
    ASSERT_TRUE(b2_slot != NULL);
    ASSERT_EQ_U64(out_id, webr_doc_id_for_lxb(doc, b2_slot->lxb_node));

    /* Exact match mismatch vs match */
    amb.exact = true;
    amb.nth   = 0;
    ASSERT_EQ_U64(webr_locator_resolve(doc, snap, &amb, &out_id, &err), WEBR_ERR_NOT_FOUND);
    amb.name     = "Add to Cart";
    amb.name_len = strlen("Add to Cart");
    ASSERT_EQ_U64(webr_locator_resolve(doc, snap, &amb, &out_id, &err), WEBR_OK);

    /* within_ref scoping to Card B resolves uniquely without nth */
    const webr_agent_node_t *card_b = find_snap_node(snap, WEBR_ROLE_REGION, "Card B");
    ASSERT_TRUE(card_b != NULL);
    webr_locator_t scoped;
    memset(&scoped, 0, sizeof(scoped));
    scoped.kind       = WEBR_LOC_SEMANTIC;
    scoped.role       = WEBR_ROLE_BUTTON;
    scoped.has_role   = true;
    scoped.name       = "Add to Cart";
    scoped.name_len   = strlen("Add to Cart");
    scoped.nth        = -1;
    scoped.within_ref = card_b->ref_id;
    ASSERT_EQ_U64(webr_locator_resolve(doc, snap, &scoped, &out_id, &err), WEBR_OK);
    ASSERT_EQ_U64(out_id, webr_doc_id_for_lxb(doc, b2_slot->lxb_node));

    /* CSS selector locator */
    webr_locator_t css_loc;
    memset(&css_loc, 0, sizeof(css_loc));
    css_loc.kind         = WEBR_LOC_SELECTOR;
    css_loc.selector     = "#b1";
    css_loc.selector_len = 3u;
    ASSERT_EQ_U64(webr_locator_resolve(doc, snap, &css_loc, &out_id, &err), WEBR_OK);
    ASSERT_EQ_U64(webr_action_check_actionable(doc, out_id, &err), WEBR_OK);

    /* Actionability rejections: hidden, pointer-events:none, disabled, inert */
    webr_node_id_t hid_id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc, NULL, "#b_hid", 6u, &hid_id), WEBR_OK);
    ASSERT_EQ_U64(webr_action_check_actionable(doc, hid_id, &err), WEBR_ERR_NOT_VISIBLE);

    webr_node_id_t pn_id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc, NULL, "#b_pn", 5u, &pn_id), WEBR_OK);
    ASSERT_EQ_U64(webr_action_check_actionable(doc, pn_id, &err), WEBR_ERR_NOT_VISIBLE);

    webr_node_id_t dis_id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc, NULL, "#b_dis", 6u, &dis_id), WEBR_OK);
    ASSERT_EQ_U64(webr_action_check_actionable(doc, dis_id, &err), WEBR_ERR_DISABLED);

    webr_node_id_t inert_id = WEBR_NODE_ID_NULL;
    ASSERT_EQ_U64(webr_dom_query_selector(doc, NULL, "#b_inert", 8u, &inert_id), WEBR_OK);
    ASSERT_EQ_U64(webr_action_check_actionable(doc, inert_id, &err), WEBR_ERR_DISABLED);

    /* Stale node detection across new document sequence */
    webr_document_t *doc2 = webr_doc_create(2u, 4u * 1024u * 1024u, "https://shop.example.com/other");
    ASSERT_TRUE(doc2 != NULL);
    ASSERT_EQ_U64(webr_doc_parse_buffer(doc2, "<p>Navigated</p>", 16u, "utf-8"), WEBR_OK);

    webr_locator_t ref_loc;
    memset(&ref_loc, 0, sizeof(ref_loc));
    ref_loc.kind   = WEBR_LOC_REF;
    ref_loc.ref_id = card_b->ref_id;
    ASSERT_EQ_U64(webr_locator_resolve(doc2, snap, &ref_loc, &out_id, &err), WEBR_ERR_STALE_NODE);

    webr_err_destroy(&err);
    webr_doc_destroy(doc2);
    test_snap_free(snap);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 6. Mode A Actions: fill, check/radio, select, details, link GET, form POST
 * ========================================================================== */

static void test_mode_a_actions_and_form_submission(void) {
    static const char html[] =
        "<!DOCTYPE html><html><body>"
        "<a id=\"go\" href=\"/checkout?from=cart\">Checkout</a>"
        "<details id=\"det\"><summary id=\"sum\">More Info</summary><p>Details body</p></details>"
        "<form id=\"order\" action=\"/submit-order\" method=\"POST\">"
        "  <input type=\"hidden\" name=\"_csrf\" value=\"tok_abc+123\">"
        "  <input id=\"name\" type=\"text\" name=\"customer\" value=\"default\">"
        "  <textarea id=\"note\" name=\"notes\"></textarea>"
        "  <label for=\"agree\">Agree</label>"
        "  <input id=\"agree\" type=\"checkbox\" name=\"terms\" value=\"yes\">"
        "  <input id=\"r_std\" type=\"radio\" name=\"ship\" value=\"standard\" checked>"
        "  <input id=\"r_exp\" type=\"radio\" name=\"ship\" value=\"express\">"
        "  <select id=\"sw\" name=\"switch\">"
        "    <option value=\"red\">Cherry Red</option>"
        "    <option value=\"brown\">Tactile Brown</option>"
        "    <option value=\"blue\">Clicky Blue</option>"
        "  </select>"
        "  <button id=\"btn_buy\" type=\"submit\" name=\"intent\" value=\"buy\">Buy Now</button>"
        "  <button id=\"btn_draft\" type=\"submit\" name=\"intent\" value=\"draft\">Save Draft</button>"
        "  <button id=\"btn_reset\" type=\"reset\">Reset</button>"
        "  <button id=\"btn_dis\" type=\"submit\" disabled>Disabled</button>"
        "</form>"
        "<form id=\"mpform\" action=\"/upload\" method=\"POST\" enctype=\"multipart/form-data\">"
        "  <input type=\"hidden\" name=\"_csrf\" value=\"mp_tok\">"
        "  <input id=\"title\" type=\"text\" name=\"title\" value=\"hello\">"
        "  <button id=\"mp_sub\" type=\"submit\">Upload</button>"
        "</form>"
        "</body></html>";

    const char      *page_url = "https://shop.example.com/cart";
    webr_document_t *doc      = parse_test_doc(html, page_url);
    ASSERT_TRUE(doc != NULL);

    webr_snapshot_t *snap = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, page_url, 200, 0, NULL, &snap), WEBR_OK);

    webr_err_state_t      err;
    webr_action_nav_req_t nav;
    webr_buf_t            summary = { NULL, 0 };
    webr_err_init(&err);
    memset(&nav, 0, sizeof(nav));

    /* 1. Click link -> GET nav_req with resolved URL */
    static const char act_link[] = "{\"op\":\"click\",\"locator\":{\"role\":\"link\",\"name\":\"Checkout\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_link, sizeof(act_link) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(nav.should_navigate);
    ASSERT_STR_EQ(nav.method, "GET");
    ASSERT_STR_EQ(nav.url, "https://shop.example.com/checkout?from=cart");
    ASSERT_TRUE(strstr(summary.data, "\"navigated\":true") != NULL);
    webr_action_nav_req_free(&nav);
    test_buf_free(&summary);

    /* 2. Fill text input & textarea */
    static const char act_fill[] = "{\"op\":\"fill\",\"locator\":{\"selector\":\"#name\"},\"value\":\"Alice Smith\"}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_fill, sizeof(act_fill) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(!nav.should_navigate);
    test_buf_free(&summary);

    static const char act_note[] = "{\"op\":\"fill\",\"locator\":{\"selector\":\"#note\"},\"value\":\"Leave at door\"}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_note, sizeof(act_note) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    test_buf_free(&summary);

    /* 3. Check checkbox via <label> click forwarding */
    static const char act_lbl[] = "{\"op\":\"click\",\"locator\":{\"selector\":\"label[for=agree]\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_lbl, sizeof(act_lbl) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(webr_dom_get_input_checked(query_slot(doc, "#agree")));
    test_buf_free(&summary);

    /* 4. Radio mutual exclusion: check #r_exp unchecks #r_std */
    ASSERT_TRUE(webr_dom_get_input_checked(query_slot(doc, "#r_std")));
    static const char act_radio[] = "{\"op\":\"check\",\"locator\":{\"selector\":\"#r_exp\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_radio, sizeof(act_radio) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(!webr_dom_get_input_checked(query_slot(doc, "#r_std")));
    ASSERT_TRUE(webr_dom_get_input_checked(query_slot(doc, "#r_exp")));
    test_buf_free(&summary);

    /* 5. Select option by visible label text ("Tactile Brown" -> value="brown") */
    static const char act_sel[] = "{\"op\":\"select\",\"locator\":{\"selector\":\"#sw\"},\"value\":\"Tactile Brown\"}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_sel, sizeof(act_sel) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    test_buf_free(&summary);

    /* 6. Toggle <details><summary> */
    static const char act_sum[] = "{\"op\":\"click\",\"locator\":{\"selector\":\"#sum\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_sum, sizeof(act_sum) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(webr_dom_has_attr(lxb_dom_interface_element(query_slot(doc, "#det")->lxb_node), "open"));
    test_buf_free(&summary);

    /* 7. Click submit button -> POST application/x-www-form-urlencoded with dirty values + _csrf + submitter */
    static const char act_sub[] = "{\"op\":\"click\",\"locator\":{\"role\":\"button\",\"name\":\"Buy Now\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_sub, sizeof(act_sub) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(nav.should_navigate);
    ASSERT_STR_EQ(nav.method, "POST");
    ASSERT_STR_EQ(nav.url, "https://shop.example.com/submit-order");
    ASSERT_STR_EQ(nav.content_type, "application/x-www-form-urlencoded");
    ASSERT_TRUE(nav.body != NULL);
    ASSERT_TRUE(strstr(nav.body, "_csrf=tok_abc%2B123") != NULL);
    ASSERT_TRUE(strstr(nav.body, "customer=Alice+Smith") != NULL);
    ASSERT_TRUE(strstr(nav.body, "notes=Leave+at+door") != NULL);
    ASSERT_TRUE(strstr(nav.body, "terms=yes") != NULL);
    ASSERT_TRUE(strstr(nav.body, "ship=express") != NULL);
    ASSERT_TRUE(strstr(nav.body, "ship=standard") == NULL);
    ASSERT_TRUE(strstr(nav.body, "switch=brown") != NULL);
    ASSERT_TRUE(strstr(nav.body, "intent=buy") != NULL);
    ASSERT_TRUE(strstr(nav.body, "intent=draft") == NULL);
    webr_action_nav_req_free(&nav);
    test_buf_free(&summary);

    /* 8. Click reset restores default value */
    static const char act_rst[] = "{\"op\":\"click\",\"locator\":{\"selector\":\"#btn_reset\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_rst, sizeof(act_rst) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    webr_str_view_t reset_v = webr_dom_get_input_value(doc, query_slot(doc, "#name"));
    ASSERT_TRUE(reset_v.ptr != NULL && reset_v.len == 7u && memcmp(reset_v.ptr, "default", 7u) == 0);
    test_buf_free(&summary);

    /* 9. Multipart form submission */
    static const char act_mp[] = "{\"op\":\"click\",\"locator\":{\"selector\":\"#mp_sub\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_mp, sizeof(act_mp) - 1u,
                                             &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(nav.should_navigate);
    ASSERT_STR_EQ(nav.method, "POST");
    ASSERT_STR_EQ(nav.url, "https://shop.example.com/upload");
    ASSERT_TRUE(strstr(nav.content_type, "multipart/form-data; boundary=") != NULL);
    ASSERT_TRUE(strstr(nav.body, "name=\"_csrf\"\r\n\r\nmp_tok\r\n") != NULL);
    ASSERT_TRUE(strstr(nav.body, "name=\"title\"\r\n\r\nhello\r\n") != NULL);
    webr_action_nav_req_free(&nav);
    test_buf_free(&summary);

    /* 10. Actionability rejection for disabled button */
    static const char act_dis[] = "{\"op\":\"click\",\"locator\":{\"selector\":\"#btn_dis\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, page_url, act_dis, sizeof(act_dis) - 1u,
                                             &nav, &summary, &err), WEBR_ERR_DISABLED);
    ASSERT_TRUE(!nav.should_navigate);

    webr_err_destroy(&err);
    test_snap_free(snap);
    webr_doc_destroy(doc);
}

/* ==========================================================================
 * 7. Edge Cases: UTF-8 Capping, scope_ref, GET Form, Multi-Select, Focus,
 *    Sitemap Index & __NUXT_DATA__ Summary
 * ========================================================================== */

static void test_edge_cases_utf8_scope_get_multiselect_and_focus(void) {
    /* 1. UTF-8 256-byte cap on CJK accname + max_text_chars truncation */
    webr_sbuf_t big_html;
    webr_sbuf_init(&big_html, NULL);
    ASSERT_TRUE(webr_sbuf_append_str(&big_html, "<!DOCTYPE html><html><body><button id=\"cjk\">"));
    for (int i = 0; i < 100; i++) {
        /* 3 bytes per char * 100 = 300 bytes -> must clamp cleanly to 255 bytes (85 chars) */
        ASSERT_TRUE(webr_sbuf_append_str(&big_html, "\xE4\xB8\xAD"));
    }
    ASSERT_TRUE(webr_sbuf_append_str(&big_html, "</button>"
        "<div id=\"ti\" tabindex=\"0\">Focusable Widget</div>"
        "<div id=\"ce\" contenteditable=\"true\">Editable</div>"
        "<section id=\"sc\" aria-label=\"Scoped Area\"><button id=\"scb\">Inside Scope</button></section>"
        "<p id=\"vh_p\" style=\"visibility:hidden\">Invisible</p>"
        "<form id=\"gf\" action=\"/search?old=1\" method=\"GET\">"
        "  <input id=\"q\" type=\"search\" name=\"q\" value=\"\">"
        "  <input id=\"ro\" type=\"text\" name=\"ro\" value=\"fixed\" readonly>"
        "  <select id=\"ms\" name=\"tags\" multiple>"
        "    <option value=\"a\">Alpha</option>"
        "    <option value=\"b\">Beta</option>"
        "    <option value=\"c\">Gamma</option>"
        "  </select>"
        "  <button id=\"gsub\" type=\"submit\">Search</button>"
        "</form>"
        "<input form=\"gf\" type=\"hidden\" name=\"ext\" value=\"extval\">"
        "<script id=\"__NUXT_DATA__\" type=\"application/json\">[1,2,{\"secret\":\"HIDDEN_NUXT\"}]</script>"
        "</body></html>"));

    webr_document_t *doc = parse_test_doc(big_html.data, "https://edge.example.com/p");
    webr_sbuf_free(&big_html);
    ASSERT_TRUE(doc != NULL);

    /* CJK AccName cleanly clamped at 255 bytes (no split UTF-8 codepoint!) */
    webr_sbuf_t cjk_name;
    webr_sbuf_init(&cjk_name, NULL);
    ASSERT_TRUE(webr_accname_compute(doc, query_slot(doc, "#cjk"), &cjk_name));
    ASSERT_EQ_U64(cjk_name.len, 255u);
    webr_sbuf_free(&cjk_name);

    webr_snapshot_t *snap = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://edge.example.com/p", 200, 0, NULL, &snap), WEBR_OK);
    ASSERT_TRUE(snap != NULL);

    /* tabindex="0" and contenteditable="true" preserved */
    ASSERT_TRUE(find_snap_node(snap, WEBR_ROLE_GENERIC_INTERACTIVE, "Focusable Widget") != NULL);
    bool found_ce = false;
    for (size_t i = 0; i < snap->node_count; i++) {
        if (snap->nodes[i].role == WEBR_ROLE_TEXTBOX &&
            (snap->nodes[i].actions & WEBR_ACT_FILL) != 0 &&
            snap->nodes[i].value.ptr &&
            strcmp(snap->nodes[i].value.ptr, "Editable") == 0) {
            found_ce = true;
            break;
        }
    }
    ASSERT_TRUE(found_ce);

    /* __NUXT_DATA__ read-only summary never leaks raw secret values */
    ASSERT_TRUE(snap->structured_json != NULL);
    ASSERT_TRUE(strstr(snap->structured_json, "__NUXT_DATA__") != NULL);
    ASSERT_TRUE(strstr(snap->structured_json, "HIDDEN_NUXT") == NULL);

    /* scope_ref by ref string ("nX") projects only scoped subtree */
    const webr_agent_node_t *sc_node = find_snap_node(snap, WEBR_ROLE_REGION, "Scoped Area");
    ASSERT_TRUE(sc_node != NULL);
    char sc_ref[24];
    (void)snprintf(sc_ref, sizeof(sc_ref), "n%u", sc_node->ref_id);

    webr_snapshot_opts_t sc_opts;
    memset(&sc_opts, 0, sizeof(sc_opts));
    sc_opts.mode      = "full";
    sc_opts.scope_ref = sc_ref;
    webr_snapshot_t *sc_snap = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://edge.example.com/p", 200, 0, &sc_opts, &sc_snap), WEBR_OK);
    ASSERT_TRUE(find_snap_node(sc_snap, WEBR_ROLE_BUTTON, "Inside Scope") != NULL);
    ASSERT_TRUE(find_snap_node(sc_snap, WEBR_ROLE_GENERIC_INTERACTIVE, "Focusable Widget") == NULL);
    test_snap_free(sc_snap);

    /* Focus op + top-level "ref" shorthand updates active_node_id & focused_ref */
    webr_err_state_t      err;
    webr_action_nav_req_t nav;
    webr_buf_t            summary = { NULL, 0 };
    webr_err_init(&err);
    memset(&nav, 0, sizeof(nav));

    const webr_agent_node_t *sc_btn = find_snap_node(snap, WEBR_ROLE_BUTTON, "Inside Scope");
    ASSERT_TRUE(sc_btn != NULL);
    char act_focus[64];
    (void)snprintf(act_focus, sizeof(act_focus), "{\"op\":\"focus\",\"ref\":\"n%u\"}", sc_btn->ref_id);
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, "https://edge.example.com/p",
                                             act_focus, strlen(act_focus), &nav, &summary, &err), WEBR_OK);
    test_buf_free(&summary);

    webr_snapshot_t *foc_snap = NULL;
    ASSERT_EQ_U64(webr_apir_build(doc, "https://edge.example.com/p", 200, 0, NULL, &foc_snap), WEBR_OK);
    ASSERT_TRUE(foc_snap->focused_ref_id > 0);
    webr_buf_t foc_json = { NULL, 0 };
    ASSERT_EQ_U64(webr_apir_serialize_json(foc_snap, &foc_json), WEBR_OK);
    ASSERT_TRUE(strstr(foc_json.data, "\"focused_ref\":\"n") != NULL);
    test_buf_free(&foc_json);
    test_snap_free(foc_snap);

    /* Readonly fill rejection & visibility:hidden click rejection */
    static const char act_ro[] = "{\"op\":\"fill\",\"locator\":{\"selector\":\"#ro\"},\"value\":\"x\"}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, "https://edge.example.com/p",
                                             act_ro, sizeof(act_ro) - 1u, &nav, &summary, &err),
                  WEBR_ERR_DISABLED);

    static const char act_vh[] = "{\"op\":\"click\",\"locator\":{\"selector\":\"#vh_p\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, "https://edge.example.com/p",
                                             act_vh, sizeof(act_vh) - 1u, &nav, &summary, &err),
                  WEBR_ERR_NOT_VISIBLE);

    /* Fill searchbox + select multiple + GET form submit (including external [form="gf"] field) */
    static const char act_q[] = "{\"op\":\"fill\",\"locator\":{\"selector\":\"#q\"},\"value\":\"hello world\"}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, "https://edge.example.com/p",
                                             act_q, sizeof(act_q) - 1u, &nav, &summary, &err), WEBR_OK);
    test_buf_free(&summary);

    static const char act_ms[] = "{\"op\":\"select\",\"locator\":{\"selector\":\"#ms\"},\"values\":[\"a\",\"Gamma\"]}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, "https://edge.example.com/p",
                                             act_ms, sizeof(act_ms) - 1u, &nav, &summary, &err), WEBR_OK);
    test_buf_free(&summary);

    static const char act_gsub[] = "{\"op\":\"click\",\"locator\":{\"selector\":\"#gsub\"}}";
    ASSERT_EQ_U64(webr_action_execute_mode_a(doc, snap, "https://edge.example.com/p",
                                             act_gsub, sizeof(act_gsub) - 1u, &nav, &summary, &err), WEBR_OK);
    ASSERT_TRUE(nav.should_navigate);
    ASSERT_STR_EQ(nav.method, "GET");
    ASSERT_TRUE(strstr(nav.url, "https://edge.example.com/search?") == nav.url);
    ASSERT_TRUE(strstr(nav.url, "old=1") == NULL);
    ASSERT_TRUE(strstr(nav.url, "q=hello+world") != NULL);
    ASSERT_TRUE(strstr(nav.url, "tags=a&tags=c") != NULL);
    ASSERT_TRUE(strstr(nav.url, "ext=extval") != NULL);
    webr_action_nav_req_free(&nav);
    test_buf_free(&summary);

    /* Sitemap index parsing & invalid XML rejection */
    static const char smi_xml[] =
        "<sitemapindex><sitemap><loc>https://edge.example.com/s1.xml</loc>"
        "<lastmod>2026-04-01</lastmod></sitemap></sitemapindex>";
    webr_snapshot_t *smi_snap = NULL;
    ASSERT_EQ_U64(webr_apir_build_feed(smi_xml, sizeof(smi_xml) - 1u,
                                       "https://edge.example.com/index.xml", 200, &smi_snap), WEBR_OK);
    ASSERT_TRUE(smi_snap != NULL && strstr(smi_snap->feed_json, "\"sitemaps\"") != NULL);
    ASSERT_TRUE(strstr(smi_snap->feed_json, "https://edge.example.com/s1.xml") != NULL);
    test_snap_free(smi_snap);

    webr_snapshot_t *bad_snap = NULL;
    ASSERT_EQ_U64(webr_apir_build_feed("<html><body>not a feed</body></html>", 36u,
                                       "https://edge.example.com/", 200, &bad_snap),
                  WEBR_ERR_INVALID_ARG);
    ASSERT_TRUE(bad_snap == NULL);

    webr_err_destroy(&err);
    test_snap_free(snap);
    webr_doc_destroy(doc);
}

int main(void) {
    RUN_TEST(test_accname_priority_and_roles);
    RUN_TEST(test_apir_folding_visibility_interactive_and_masking);
    RUN_TEST(test_extractors_forms_and_structured_data);
    RUN_TEST(test_feed_parsers_rss_atom_sitemap);
    RUN_TEST(test_locator_and_actionability);
    RUN_TEST(test_mode_a_actions_and_form_submission);
    RUN_TEST(test_edge_cases_utf8_scope_get_multiselect_and_focus);

    printf("========================================\n");
    printf("WebR M1 semantic & action tests: %d run, %d failed\n", g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
