# ==============================================================================
# WebR Trimmed Lexbor v3.0.1 CMake Module
#
# Builds ONLY the Lexbor modules required by WebR without modifying any files
# inside third_party/lexbor/:
#   - core (+ platform port), tag, ns, dom, html, css, selectors, url, punycode
#   - encoding (with cmake/lexbor_encoding_res.c replacing upstream res.c so
#     unused encoding tables are garbage-collected by --gc-sections)
#   - unicode: lightweight Punycode IDNA bridge (cmake/lexbor_idna_lite.c, ~3 KB)
#     by default, avoiding Lexbor's 756 KB unicode/res.h table unless
#     WEBR_ENABLE_FULL_UNICODE_IDNA=ON.
#
# Explicitly excludes unused Lexbor modules: engine, style, utils.
# ==============================================================================

set(WEBR_LEXBOR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lexbor")
set(WEBR_LEXBOR_SRC  "${WEBR_LEXBOR_ROOT}/source")

if(NOT EXISTS "${WEBR_LEXBOR_SRC}/lexbor/core/base.h")
    message(FATAL_ERROR
        "Lexbor sources not found at ${WEBR_LEXBOR_ROOT}. "
        "Run ./scripts/fetch_deps.sh first.")
endif()

if(WIN32)
    set(WEBR_LEXBOR_PORT "windows_nt")
else()
    set(WEBR_LEXBOR_PORT "posix")
endif()

set(WEBR_LEXBOR_MODULES
    core
    tag
    ns
    dom
    html
    css
    selectors
    url
    punycode
)

set(WEBR_LEXBOR_SOURCES "")

foreach(_mod IN LISTS WEBR_LEXBOR_MODULES)
    file(GLOB_RECURSE _mod_srcs CONFIGURE_DEPENDS
        "${WEBR_LEXBOR_SRC}/lexbor/${_mod}/*.c"
    )
    list(APPEND WEBR_LEXBOR_SOURCES ${_mod_srcs})

    set(_port_dir "${WEBR_LEXBOR_SRC}/lexbor/ports/${WEBR_LEXBOR_PORT}/lexbor/${_mod}")
    if(IS_DIRECTORY "${_port_dir}")
        file(GLOB_RECURSE _port_srcs CONFIGURE_DEPENDS
            "${_port_dir}/*.c"
        )
        list(APPEND WEBR_LEXBOR_SOURCES ${_port_srcs})
    endif()
endforeach()

# Encoding module: include upstream decode/encode/tables, but swap res.c for
# WebR's trimmed dispatch table so unreferenced legacy tables are GC'd.
file(GLOB _enc_srcs CONFIGURE_DEPENDS
    "${WEBR_LEXBOR_SRC}/lexbor/encoding/*.c"
)
list(FILTER _enc_srcs EXCLUDE REGEX "/encoding/res\\.c$")
list(APPEND WEBR_LEXBOR_SOURCES
    ${_enc_srcs}
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lexbor_encoding_res.c"
)

# Unicode / IDNA support required by lexbor/url:
if(WEBR_ENABLE_FULL_UNICODE_IDNA)
    file(GLOB_RECURSE _unicode_srcs CONFIGURE_DEPENDS
        "${WEBR_LEXBOR_SRC}/lexbor/unicode/*.c"
    )
    list(APPEND WEBR_LEXBOR_SOURCES ${_unicode_srcs})
    message(STATUS "Lexbor IDNA: full upstream unicode/res.h (~756 KB)")
else()
    list(APPEND WEBR_LEXBOR_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lexbor_idna_lite.c"
    )
    message(STATUS "Lexbor IDNA: lightweight Punycode bridge (~3 KB)")
endif()

add_library(webr_lexbor STATIC ${WEBR_LEXBOR_SOURCES})

target_include_directories(webr_lexbor BEFORE PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lexbor_overrides"
)
target_include_directories(webr_lexbor PUBLIC
    "${WEBR_LEXBOR_SRC}"
)

target_compile_definitions(webr_lexbor
    PUBLIC
        LEXBOR_STATIC
    PRIVATE
        $<$<BOOL:${WEBR_ENABLE_CJK_ENCODINGS}>:WEBR_ENABLE_CJK_ENCODINGS=1>
        $<$<BOOL:${WEBR_ENABLE_CJK_ENCODE}>:WEBR_ENABLE_CJK_ENCODE=1>
)

if(MSVC)
    target_compile_options(webr_lexbor PRIVATE /W0)
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(webr_lexbor PRIVATE
        -Wno-unused-parameter
        -Wno-sign-compare
        -Wno-missing-field-initializers
        -Wno-implicit-fallthrough
        -Wno-unused-function
        -Wno-pedantic
    )
endif()

if(UNIX AND NOT APPLE)
    target_link_libraries(webr_lexbor PUBLIC m)
endif()
