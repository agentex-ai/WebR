/* ==========================================================================
 * Minimal C++17 RAII Embedding Example for WebR (libwebr)
 *
 * Compile & Run:
 *   Linux:
 *     c++ -std=c++17 -O2 -Iinclude examples/cpp_embed.cpp -L/path/to/lib -lwebr \
 *         -Wl,-rpath,/path/to/lib -o cpp_embed && ./cpp_embed
 *   macOS:
 *     clang++ -std=c++17 -O2 -Iinclude examples/cpp_embed.cpp -L/path/to/lib -lwebr \
 *             -Wl,-rpath,/path/to/lib -o cpp_embed && ./cpp_embed
 *   Windows (MSVC x64 Developer Prompt):
 *     cl /std:c++17 /EHsc /utf-8 /O2 /DWEBR_USING_SHARED /Iinclude examples\cpp_embed.cpp ^
 *        /link /LIBPATH:path\to\lib webr.lib /OUT:cpp_embed.exe
 * ========================================================================== */

#include "webr/webr.h"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace webr_cpp {

struct EngineDeleter  { void operator()(webr_engine_t  *p) const { webr_engine_destroy(p); } };
struct SessionDeleter { void operator()(webr_session_t *p) const { webr_session_destroy(p); } };
struct PageDeleter    { void operator()(webr_page_t    *p) const { webr_page_destroy(p); } };

using EnginePtr  = std::unique_ptr<webr_engine_t,  EngineDeleter>;
using SessionPtr = std::unique_ptr<webr_session_t, SessionDeleter>;
using PagePtr    = std::unique_ptr<webr_page_t,    PageDeleter>;

static void check(webr_status_t st, const webr_session_t *sess, const char *op) {
    if (st == WEBR_OK) return;
    const webr_error_info_t *err = sess ? webr_session_last_error(sess) : nullptr;
    std::string msg = std::string(op) + " failed (status=" + std::to_string(static_cast<int>(st)) + ")";
    if (err && err->message) {
        msg += ": ";
        msg += err->message;
    }
    throw std::runtime_error(msg);
}

static std::string take_buf(webr_buf_t &buf) {
    std::string out(buf.data ? buf.data : "", buf.len);
    webr_buf_free(&buf);
    return out;
}

} // namespace webr_cpp

int main() {
    using namespace webr_cpp;

    std::cout << "libwebr version: " << webr_version_string() << "\n";

    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);

    webr_engine_t  *raw_engine  = nullptr;
    webr_session_t *raw_session = nullptr;
    webr_page_t    *raw_page    = nullptr;

    check(webr_engine_create(&cfg, &raw_engine), nullptr, "webr_engine_create");
    EnginePtr engine(raw_engine);

    check(webr_session_create(engine.get(), &raw_session), nullptr, "webr_session_create");
    SessionPtr session(raw_session);

    check(webr_page_create(session.get(), &raw_page), session.get(), "webr_page_create");
    PagePtr page(raw_page);

    constexpr std::string_view html =
        "<!doctype html><html><head><title>WebR C++17 Demo</title></head>"
        "<body><main><h1>Hello C++17</h1>"
        "<button type='button' onclick=\"document.title='Clicked!'\">Trigger</button>"
        "</main></body></html>";

    check(webr_page_load_html(page.get(), html.data(), html.size(), "https://example.test/"),
          session.get(), "webr_page_load_html");

    webr_buf_t act_buf{nullptr, 0};
    constexpr std::string_view click_json =
        R"({"op":"click","locator":{"role":"button","name":"Trigger"}})";
    check(webr_page_act_json(page.get(), click_json.data(), click_json.size(), &act_buf),
          session.get(), "webr_page_act_json");
    std::cout << "Action result: " << take_buf(act_buf) << "\n";

    webr_buf_t snap_buf{nullptr, 0};
    check(webr_page_snapshot_json(page.get(), nullptr, &snap_buf),
          session.get(), "webr_page_snapshot_json");
    std::string snap_json = take_buf(snap_buf);
    std::cout << "APIR snapshot (" << snap_json.size() << " bytes)\n";

    webr_buf_t js_buf{nullptr, 0};
    constexpr std::string_view script = "document.title";
    check(webr_page_eval_js(page.get(), script.data(), script.size(), &js_buf),
          session.get(), "webr_page_eval_js");
    std::cout << "Updated title: " << take_buf(js_buf) << "\n";

    // RAII destroys in exact reverse order: page -> session -> engine
    return 0;
}
