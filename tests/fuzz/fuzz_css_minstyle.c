#include "base/webr_base.h"
#include "dom/webr_dom.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char k_fixture_html[] =
    "<!DOCTYPE html><html lang=\"en\"><head><title>CSS Fuzz</title></head><body>"
    "<main id=\"app\" class=\"container active\" data-tags=\"alpha beta secret\">"
    "  <h1 id=\"title\" class=\"hd\">Heading</h1>"
    "  <div id=\"box\" class=\"card primary\" data-role=\"panel\">"
    "    <p id=\"p1\" class=\"txt\">Paragraph 1</p>"
    "    <span id=\"s1\" class=\"badge\">Badge</span>"
    "    <div id=\"empty-box\" class=\"maybe-empty\"></div>"
    "  </div>"
    "  <ul id=\"list\">"
    "    <li id=\"li1\" class=\"item first\">Item 1</li>"
    "    <li id=\"li2\" class=\"item gone\">Item 2</li>"
    "    <li id=\"li3\" class=\"item last\">Item 3</li>"
    "  </ul>"
    "  <form id=\"f\">"
    "    <input id=\"chk\" type=\"checkbox\" checked>"
    "    <div id=\"panel\" class=\"adj\">Panel</div>"
    "    <button id=\"btn\" type=\"button\">Click</button>"
    "    <button id=\"dbtn\" type=\"button\" disabled>Disabled</button>"
    "  </form>"
    "  <div id=\"hid\" hidden>Hidden</div>"
    "  <div id=\"aria\" aria-hidden=\"true\">AriaHidden</div>"
    "</main></body></html>";

static void eval_all_elements(webr_document_t *doc) {
    if (!doc || !doc->lxb_doc) {
        return;
    }
    lxb_dom_node_t *cur = lxb_dom_interface_node(doc->lxb_doc);
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
            if (slot) {
                (void)webr_style_eval_slot(doc, slot);
                (void)webr_style_is_visible(doc, slot);
                (void)webr_style_is_subtree_pruned(doc, slot);
                (void)webr_style_is_pointer_none(doc, slot);
                (void)webr_style_is_cursor_pointer(doc, slot);
            }
        }
        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur && !cur->next) {
                cur = cur->parent;
            }
            if (cur) {
                cur = cur->next;
            }
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!data && size > 0) {
        return 0;
    }
    if (size > 262144u) {
        return 0;
    }

    webr_document_t *doc = webr_doc_create(1u, 8u * 1024u * 1024u, "https://fuzz.invalid/");
    if (!doc) {
        return 0;
    }

    if (webr_doc_parse_buffer(doc, k_fixture_html, sizeof(k_fixture_html) - 1u, NULL) == WEBR_OK) {
        const char *css_ptr = data ? (const char *)data : "";
        (void)webr_style_add_stylesheet(doc, css_ptr, size);
        eval_all_elements(doc);

        /* Also exercise inline style attribute evaluation on #box */
        webr_node_id_t box_id = WEBR_NODE_ID_NULL;
        if (webr_dom_query_selector(doc, NULL, "#box", 4u, &box_id) == WEBR_OK) {
            webr_node_slot_t *box = webr_doc_resolve_id(doc, box_id);
            if (box) {
                size_t inline_len = (size < 4096u) ? size : 4096u;
                if (webr_dom_set_attr(doc, box, "style", 5u, css_ptr, inline_len) == WEBR_OK) {
                    (void)webr_style_eval_slot(doc, box);
                    (void)webr_style_is_visible(doc, box);
                }
            }
        }
    }

    webr_doc_destroy(doc);
    return 0;
}

#ifdef WEBR_FUZZ_STANDALONE

static uint32_t fuzz_xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void run_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > 262144L) {
        fclose(fp);
        return;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (buf) {
        size_t n = fread(buf, 1u, (size_t)sz, fp);
        LLVMFuzzerTestOneInput(buf, n);
        free(buf);
    }
    fclose(fp);
}

int main(int argc, char **argv) {
    static const char *const k_seeds[] = {
        "",
        "div { display: none; }",
        ".card { visibility: hidden; opacity: 0; pointer-events: none; cursor: pointer; content-visibility: hidden; }",
        "#box { display: block !important; visibility: visible !important; }",
        "@media screen and (min-width: 1024px) { #title { display: none; } } @media print { #p1 { display: none; } }",
        "@media (max-width: 767px) { #p1 { opacity: 0; } } @media (min-width: 100px) and (max-width: 2000px) { #s1 { cursor: pointer; } }",
        "@charset \"utf-8\"; @import url('a.css'); @font-face { font-family: 'X'; display: none; } @keyframes k { 0% { opacity: 0; } 100% { opacity: 1; } }",
        "ul > li.gone, .card + .item, #chk:checked + #panel, #chk ~ button:disabled { display: none; pointer-events: none; }",
        "div:not(.primary):not(#title) { visibility: collapse; } ul#list > li:first-child { cursor: pointer; } ul#list > li:last-child { opacity: 0.0; }",
        "div.maybe-empty:empty { display: none; } [data-tags~=\"secret\"] { display: none; } [data-role^=\"pan\"] { cursor: pointer; }",
        "#box::before { display: none; } #box::after { visibility: hidden; }",
        "/* unclosed comment { display: none; ",
        "div { display: \"unterminated string; visibility: hidden",
        "{{{{{{{{{{{}}}}}}}}}}} @media (((((((( { a { b { c { display: none; } } } }",
        ":not(:not(:not(:not(div)))) { display: none; }",
        "[attr===\"val\"][[[[[ { display: none !important !important; opacity: -999999999999999999999; }",
        "a, b, c, d, , , , { ; ; ; display: ; visibility: ; opacity: NaN; pointer-events: ???; }",
        "@supports (display: grid) { @layer base { #box { display: contents; } } }",
        "display: none; visibility: hidden; opacity: 0; cursor: pointer;",
    };

    size_t ran = 0;
    for (size_t i = 0; i < sizeof(k_seeds) / sizeof(k_seeds[0]); i++) {
        LLVMFuzzerTestOneInput((const uint8_t *)k_seeds[i], strlen(k_seeds[i]));
        ran++;
    }

    /* Binary + embedded NUL stress seed */
    {
        static const uint8_t k_bin[] = {
            '#', 'b', 'o', 'x', '{', 'd', 'i', 's', 'p', 'l', 'a', 'y', ':', '\0',
            'n', 'o', 'n', 'e', ';', 0xFF, 0xFE, '{', '}', '@', '\0', 'm', 'e', 'd', 'i', 'a'
        };
        LLVMFuzzerTestOneInput(k_bin, sizeof(k_bin));
        ran++;
    }

    /* Deterministic mutations */
    uint32_t rng = 0x2468ACE1u;
    uint8_t  mut[512];
    for (size_t iter = 0; iter < 150u; iter++) {
        size_t idx = (size_t)(fuzz_xorshift32(&rng) % (sizeof(k_seeds) / sizeof(k_seeds[0])));
        size_t len = strlen(k_seeds[idx]);
        if (len > sizeof(mut)) {
            len = sizeof(mut);
        }
        if (len > 0) {
            memcpy(mut, k_seeds[idx], len);
            size_t flips = 1u + (size_t)(fuzz_xorshift32(&rng) % 8u);
            for (size_t f = 0; f < flips; f++) {
                size_t p = (size_t)(fuzz_xorshift32(&rng) % len);
                mut[p] ^= (uint8_t)(fuzz_xorshift32(&rng) & 0xFFu);
            }
            if ((fuzz_xorshift32(&rng) & 3u) == 0u && len > 1u) {
                len = (size_t)(fuzz_xorshift32(&rng) % len);
            }
        }
        LLVMFuzzerTestOneInput(mut, len);
        ran++;
    }

    for (int i = 1; i < argc; i++) {
        run_file(argv[i]);
        ran++;
    }

    printf("[PASS] fuzz_css_minstyle standalone: %zu inputs executed cleanly\n", ran);
    return 0;
}

#endif /* WEBR_FUZZ_STANDALONE */
