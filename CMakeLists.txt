cmake_minimum_required(VERSION 3.16)

project(webr VERSION 0.1.0 LANGUAGES C)

# ==============================================================================
# Language & Global Settings (Pure C11, zero C++ / libstdc++)
# ==============================================================================
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type (Release, Debug, RelWithDebInfo, MinSizeRel)" FORCE)
endif()

include(CheckCCompilerFlag)

# ==============================================================================
# Build Options (RFC-0001 §6, CHECKLIST §0.1)
# ==============================================================================
if(WIN32)
    set(_WEBR_DEFAULT_PROFILE "portable")
else()
    set(_WEBR_DEFAULT_PROFILE "minimal")
endif()
set(WEBR_PROFILE "${_WEBR_DEFAULT_PROFILE}" CACHE STRING "Build profile: minimal (system libcurl) or portable (static HTTP+TLS)")
set_property(CACHE WEBR_PROFILE PROPERTY STRINGS "minimal" "portable")

option(WEBR_ENABLE_CJK_ENCODINGS     "Include GB18030/GBK, Shift-JIS, EUC-KR decoders in Lexbor" ON)
option(WEBR_ENABLE_CJK_ENCODE        "Also include reverse CJK encode tables (+228 KB)" OFF)
option(WEBR_ENABLE_FULL_UNICODE_IDNA "Use full Lexbor unicode/res.h IDNA tables (+756 KB) instead of Punycode-lite" OFF)
option(WEBR_ENABLE_SQLITE            "Enable optional SQLite persistence backend" OFF)
option(WEBR_ENABLE_SANITIZERS        "Build with ASan + UBSan (disables LTO/size stripping)" OFF)
option(WEBR_BUILD_TESTS              "Build unit and integration tests" ON)
option(WEBR_BUILD_NODE_ADDON         "Build self-contained Node-API v8 native addon (webr_addon.node)" OFF)

message(STATUS "WebR v${PROJECT_VERSION} | Profile=${WEBR_PROFILE} | BuildType=${CMAKE_BUILD_TYPE}")
message(STATUS "  WEBR_ENABLE_CJK_ENCODINGS     = ${WEBR_ENABLE_CJK_ENCODINGS}")
message(STATUS "  WEBR_ENABLE_CJK_ENCODE        = ${WEBR_ENABLE_CJK_ENCODE}")
message(STATUS "  WEBR_ENABLE_FULL_UNICODE_IDNA = ${WEBR_ENABLE_FULL_UNICODE_IDNA}")
message(STATUS "  WEBR_ENABLE_SQLITE            = ${WEBR_ENABLE_SQLITE}")
message(STATUS "  WEBR_ENABLE_SANITIZERS        = ${WEBR_ENABLE_SANITIZERS}")
message(STATUS "  WEBR_BUILD_TESTS              = ${WEBR_BUILD_TESTS}")
message(STATUS "  WEBR_BUILD_NODE_ADDON         = ${WEBR_BUILD_NODE_ADDON}")

# ==============================================================================
# Toolchain Flags (Release Size Profile vs Sanitizers vs Debug)
# Supports Linux (GCC/Clang), macOS (AppleClang/Clang), Windows (MSVC/MinGW)
# ==============================================================================
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_compile_definitions(_GNU_SOURCE)
elseif(APPLE)
    add_compile_definitions(_DARWIN_C_SOURCE)
elseif(WIN32)
    add_compile_definitions(
        _WIN32_WINNT=0x0601
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
    if(MSVC OR CMAKE_C_COMPILER_ID STREQUAL "Clang")
        add_compile_definitions(
            _CRT_SECURE_NO_WARNINGS
            _CRT_NONSTDC_NO_DEPRECATE
        )
    endif()
endif()

set(WEBR_COMMON_C_FLAGS "")
set(WEBR_COMMON_LINK_FLAGS "")

if(MSVC)
    list(APPEND WEBR_COMMON_C_FLAGS /utf-8)
    check_c_compiler_flag(/experimental:c11atomics WEBR_HAS_MSVC_C11_ATOMICS)
    if(WEBR_HAS_MSVC_C11_ATOMICS)
        list(APPEND WEBR_COMMON_C_FLAGS /experimental:c11atomics)
    endif()
    if(WEBR_ENABLE_SANITIZERS)
        list(APPEND WEBR_COMMON_C_FLAGS /Od /Zi /fsanitize=address)
    elseif(CMAKE_BUILD_TYPE STREQUAL "Debug")
        list(APPEND WEBR_COMMON_C_FLAGS /Od /Zi)
    else()
        string(REPLACE "/O2" "/O1" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")
        string(REPLACE "/O2" "/O1" CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO}")
        list(APPEND WEBR_COMMON_C_FLAGS /Gw /Gy /GL)
        list(APPEND WEBR_COMMON_LINK_FLAGS /LTCG /OPT:REF /OPT:ICF)
    endif()
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    if(WEBR_ENABLE_SANITIZERS)
        list(APPEND WEBR_COMMON_C_FLAGS
            -O1
            -g
            -fno-omit-frame-pointer
            -fsanitize=address,undefined
            -fno-sanitize-recover=all
            -ffunction-sections
            -fdata-sections
        )
        if(NOT WIN32)
            list(APPEND WEBR_COMMON_C_FLAGS -fvisibility=hidden)
        endif()
        list(APPEND WEBR_COMMON_LINK_FLAGS
            -fsanitize=address,undefined
            -fno-sanitize-recover=all
        )
        if(APPLE)
            list(APPEND WEBR_COMMON_LINK_FLAGS -Wl,-dead_strip)
        elseif(UNIX)
            list(APPEND WEBR_COMMON_LINK_FLAGS
                -Wl,--gc-sections
                -Wl,--as-needed
                -Wl,-z,relro
                -Wl,-z,now
                -Wl,-z,noexecstack
            )
        else()
            list(APPEND WEBR_COMMON_LINK_FLAGS -Wl,--gc-sections)
        endif()
    elseif(CMAKE_BUILD_TYPE STREQUAL "Debug")
        list(APPEND WEBR_COMMON_C_FLAGS
            -O0
            -g
            -fno-omit-frame-pointer
            -ffunction-sections
            -fdata-sections
        )
        if(NOT WIN32)
            list(APPEND WEBR_COMMON_C_FLAGS -fvisibility=hidden)
        endif()
        if(APPLE)
            list(APPEND WEBR_COMMON_LINK_FLAGS -Wl,-dead_strip)
        elseif(UNIX)
            list(APPEND WEBR_COMMON_LINK_FLAGS
                -Wl,--gc-sections
                -Wl,--as-needed
                -Wl,-z,relro
                -Wl,-z,now
                -Wl,-z,noexecstack
            )
        else()
            list(APPEND WEBR_COMMON_LINK_FLAGS -Wl,--gc-sections)
        endif()
    else()
        # Release Size Profile (RFC-0001 §6.3)
        list(APPEND WEBR_COMMON_C_FLAGS
            -Os
            -ffunction-sections
            -fdata-sections
            -fno-unwind-tables
            -fno-asynchronous-unwind-tables
            -fno-math-errno
        )
        if(NOT WIN32)
            list(APPEND WEBR_COMMON_C_FLAGS -fvisibility=hidden -fstack-protector-strong)
        endif()
        if(APPLE)
            list(APPEND WEBR_COMMON_C_FLAGS -flto=thin)
            list(APPEND WEBR_COMMON_LINK_FLAGS -Os -flto=thin -Wl,-dead_strip)
        elseif(UNIX)
            list(APPEND WEBR_COMMON_C_FLAGS -flto=auto -fmerge-all-constants)
            list(APPEND WEBR_COMMON_LINK_FLAGS
                -Os
                -flto=auto
                -Wl,--gc-sections
                -Wl,--as-needed
                -Wl,-z,relro
                -Wl,-z,now
                -Wl,-z,noexecstack
            )
        else()
            list(APPEND WEBR_COMMON_LINK_FLAGS -Os -Wl,--gc-sections)
        endif()
    endif()
endif()

# Apply common flags globally so third-party static archives inherit LTO /
# section-splitting / visibility / sanitizer instrumentation uniformly.
add_compile_options(${WEBR_COMMON_C_FLAGS})
add_link_options(${WEBR_COMMON_LINK_FLAGS})

set(WEBR_STRICT_WARNINGS "")
if(MSVC)
    set(WEBR_STRICT_WARNINGS /W3 /wd4100 /wd4244 /wd4267 /wd4996)
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(WEBR_STRICT_WARNINGS
        -Wall
        -Wextra
        -Wshadow
        -Wstrict-prototypes
        -Wno-unused-parameter
    )
endif()

set(WEBR_EXE_STACK_LINK_FLAGS "")
if(WIN32)
    if(MSVC)
        set(WEBR_EXE_STACK_LINK_FLAGS /STACK:8388608)
    else()
        set(WEBR_EXE_STACK_LINK_FLAGS -Wl,--stack,8388608)
    endif()
endif()

# ==============================================================================
# System Dependencies
# ==============================================================================
find_package(Threads REQUIRED)

set(WEBR_SYSTEM_LIBS Threads::Threads)
if(WIN32)
    list(APPEND WEBR_SYSTEM_LIBS ws2_32 bcrypt crypt32)
elseif(UNIX AND NOT APPLE)
    list(APPEND WEBR_SYSTEM_LIBS m)
endif()

set(WEBR_HAVE_CURL 0)
if(WEBR_PROFILE STREQUAL "minimal")
    find_package(CURL QUIET)
    if(CURL_FOUND)
        list(APPEND WEBR_SYSTEM_LIBS CURL::libcurl)
        set(WEBR_HAVE_CURL 1)
        message(STATUS "Network backend (minimal): libcurl ${CURL_VERSION_STRING}")
    else()
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(LIBCURL QUIET IMPORTED_TARGET libcurl)
            if(LIBCURL_FOUND)
                list(APPEND WEBR_SYSTEM_LIBS PkgConfig::LIBCURL)
                set(WEBR_HAVE_CURL 1)
                message(STATUS "Network backend (minimal): libcurl ${LIBCURL_VERSION} (pkg-config)")
            endif()
        endif()
    endif()
    if(NOT WEBR_HAVE_CURL)
        message(FATAL_ERROR "libcurl development headers not found; required for WEBR_PROFILE=minimal.")
    endif()
elseif(WEBR_PROFILE STREQUAL "portable")
    message(STATUS "Network backend (portable): native HTTP/1.1 + static trimmed mbedTLS + miniz (zero libcurl)")
else()
    message(FATAL_ERROR "Unknown WEBR_PROFILE='${WEBR_PROFILE}'. Expected 'minimal' or 'portable'.")
endif()

if(WEBR_ENABLE_SQLITE)
    find_package(SQLite3 REQUIRED)
    list(APPEND WEBR_SYSTEM_LIBS SQLite::SQLite3)
endif()

# ==============================================================================
# Third-Party Dependencies (Non-destructive integration from third_party/)
# ==============================================================================

# 1. Lexbor v3.0.1 (trimmed module subset + trimmed encoding dispatch + IDNA-lite)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/lexbor_trimmed.cmake")

# 2. QuickJS-NG v0.19.0 (core engine only: no quickjs-libc, CLI, or debugger)
set(WEBR_QJS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/quickjs-ng")
if(NOT EXISTS "${WEBR_QJS_ROOT}/quickjs.c")
    message(FATAL_ERROR
        "QuickJS-NG sources not found at ${WEBR_QJS_ROOT}. "
        "Run ./scripts/fetch_deps.sh first.")
endif()

add_library(webr_qjs STATIC
    "${WEBR_QJS_ROOT}/dtoa.c"
    "${WEBR_QJS_ROOT}/libregexp.c"
    "${WEBR_QJS_ROOT}/libunicode.c"
    "${WEBR_QJS_ROOT}/quickjs.c"
)
target_include_directories(webr_qjs PUBLIC "${WEBR_QJS_ROOT}")
target_compile_definitions(webr_qjs PRIVATE QUICKJS_NG_BUILD)
if(MSVC)
    target_compile_options(webr_qjs PRIVATE
        /J
        /W0
    )
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(webr_qjs PRIVATE
        -funsigned-char
        -Wno-unused-parameter
        -Wno-sign-compare
        -Wno-missing-field-initializers
        -Wno-implicit-fallthrough
        -Wno-unused-but-set-variable
        -Wno-unused-result
        -Wno-array-bounds
        -Wno-format-nonliteral
    )
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        target_compile_options(webr_qjs PRIVATE
            -Wno-stringop-truncation
            -Wno-maybe-uninitialized
        )
    endif()
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(webr_qjs PUBLIC m Threads::Threads)
endif()

# 3. yyjson 0.13.0 (single-file C11 build with minimal footprint defines)
set(WEBR_YYJSON_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson")
if(NOT EXISTS "${WEBR_YYJSON_ROOT}/src/yyjson.c")
    message(FATAL_ERROR
        "yyjson sources not found at ${WEBR_YYJSON_ROOT}. "
        "Run ./scripts/fetch_deps.sh first.")
endif()

add_library(webr_yyjson STATIC
    "${WEBR_YYJSON_ROOT}/src/yyjson.c"
)
target_include_directories(webr_yyjson PUBLIC "${WEBR_YYJSON_ROOT}/src")
target_compile_definitions(webr_yyjson PUBLIC
    YYJSON_DISABLE_FAST_FP_CONV=1
    YYJSON_DISABLE_UTILS=1
    YYJSON_DISABLE_FILE=1
    YYJSON_DISABLE_INCR_READER=1
    YYJSON_DISABLE_NON_STANDARD=1
)
if(MSVC)
    target_compile_options(webr_yyjson PRIVATE /FIstdio.h /W0)
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    # yyjson 0.13.0 omits <stdio.h> when YYJSON_DISABLE_FILE=1, but still calls
    # snprintf() when YYJSON_DISABLE_FAST_FP_CONV=1; force-include <stdio.h>
    # cleanly without modifying third_party/yyjson.
    target_compile_options(webr_yyjson PRIVATE
        -include stdio.h
        -Wno-unused-parameter
        -Wno-unused-function
    )
endif()

# 4. Portable-profile dependencies: trimmed static Mbed TLS 3.6.x + miniz 3.0.2
set(WEBR_NET_BACKEND_LIBS "")
if(WEBR_PROFILE STREQUAL "portable")
    set(WEBR_MBEDTLS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls")
    set(WEBR_MBEDTLS_CFG  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/mbedtls_webr_config.h")
    if(NOT EXISTS "${WEBR_MBEDTLS_ROOT}/library/ssl_tls.c")
        message(FATAL_ERROR
            "Mbed TLS sources not found at ${WEBR_MBEDTLS_ROOT}. "
            "Run ./scripts/fetch_deps.sh --portable first.")
    endif()

    set(WEBR_MBEDTLS_SOURCES
        "${WEBR_MBEDTLS_ROOT}/library/aes.c"
        "${WEBR_MBEDTLS_ROOT}/library/aesce.c"
        "${WEBR_MBEDTLS_ROOT}/library/aesni.c"
        "${WEBR_MBEDTLS_ROOT}/library/aria.c"
        "${WEBR_MBEDTLS_ROOT}/library/asn1parse.c"
        "${WEBR_MBEDTLS_ROOT}/library/asn1write.c"
        "${WEBR_MBEDTLS_ROOT}/library/base64.c"
        "${WEBR_MBEDTLS_ROOT}/library/bignum.c"
        "${WEBR_MBEDTLS_ROOT}/library/bignum_core.c"
        "${WEBR_MBEDTLS_ROOT}/library/bignum_mod.c"
        "${WEBR_MBEDTLS_ROOT}/library/bignum_mod_raw.c"
        "${WEBR_MBEDTLS_ROOT}/library/block_cipher.c"
        "${WEBR_MBEDTLS_ROOT}/library/camellia.c"
        "${WEBR_MBEDTLS_ROOT}/library/ccm.c"
        "${WEBR_MBEDTLS_ROOT}/library/chacha20.c"
        "${WEBR_MBEDTLS_ROOT}/library/chachapoly.c"
        "${WEBR_MBEDTLS_ROOT}/library/cipher.c"
        "${WEBR_MBEDTLS_ROOT}/library/cipher_wrap.c"
        "${WEBR_MBEDTLS_ROOT}/library/cmac.c"
        "${WEBR_MBEDTLS_ROOT}/library/constant_time.c"
        "${WEBR_MBEDTLS_ROOT}/library/ctr_drbg.c"
        "${WEBR_MBEDTLS_ROOT}/library/debug.c"
        "${WEBR_MBEDTLS_ROOT}/library/des.c"
        "${WEBR_MBEDTLS_ROOT}/library/dhm.c"
        "${WEBR_MBEDTLS_ROOT}/library/ecdh.c"
        "${WEBR_MBEDTLS_ROOT}/library/ecdsa.c"
        "${WEBR_MBEDTLS_ROOT}/library/ecjpake.c"
        "${WEBR_MBEDTLS_ROOT}/library/ecp.c"
        "${WEBR_MBEDTLS_ROOT}/library/ecp_curves.c"
        "${WEBR_MBEDTLS_ROOT}/library/entropy.c"
        "${WEBR_MBEDTLS_ROOT}/library/entropy_poll.c"
        "${WEBR_MBEDTLS_ROOT}/library/error.c"
        "${WEBR_MBEDTLS_ROOT}/library/gcm.c"
        "${WEBR_MBEDTLS_ROOT}/library/hkdf.c"
        "${WEBR_MBEDTLS_ROOT}/library/hmac_drbg.c"
        "${WEBR_MBEDTLS_ROOT}/library/lmots.c"
        "${WEBR_MBEDTLS_ROOT}/library/lms.c"
        "${WEBR_MBEDTLS_ROOT}/library/md.c"
        "${WEBR_MBEDTLS_ROOT}/library/md5.c"
        "${WEBR_MBEDTLS_ROOT}/library/memory_buffer_alloc.c"
        "${WEBR_MBEDTLS_ROOT}/library/mps_reader.c"
        "${WEBR_MBEDTLS_ROOT}/library/mps_trace.c"
        "${WEBR_MBEDTLS_ROOT}/library/net_sockets.c"
        "${WEBR_MBEDTLS_ROOT}/library/nist_kw.c"
        "${WEBR_MBEDTLS_ROOT}/library/oid.c"
        "${WEBR_MBEDTLS_ROOT}/library/padlock.c"
        "${WEBR_MBEDTLS_ROOT}/library/pem.c"
        "${WEBR_MBEDTLS_ROOT}/library/pk.c"
        "${WEBR_MBEDTLS_ROOT}/library/pk_ecc.c"
        "${WEBR_MBEDTLS_ROOT}/library/pk_wrap.c"
        "${WEBR_MBEDTLS_ROOT}/library/pkcs12.c"
        "${WEBR_MBEDTLS_ROOT}/library/pkcs5.c"
        "${WEBR_MBEDTLS_ROOT}/library/pkcs7.c"
        "${WEBR_MBEDTLS_ROOT}/library/pkparse.c"
        "${WEBR_MBEDTLS_ROOT}/library/pkwrite.c"
        "${WEBR_MBEDTLS_ROOT}/library/platform.c"
        "${WEBR_MBEDTLS_ROOT}/library/platform_util.c"
        "${WEBR_MBEDTLS_ROOT}/library/poly1305.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_aead.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_cipher.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_client.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_driver_wrappers_no_static.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_ecp.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_ffdh.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_hash.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_mac.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_pake.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_random.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_rsa.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_se.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_slot_management.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_crypto_storage.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_its_file.c"
        "${WEBR_MBEDTLS_ROOT}/library/psa_util.c"
        "${WEBR_MBEDTLS_ROOT}/library/ripemd160.c"
        "${WEBR_MBEDTLS_ROOT}/library/rsa.c"
        "${WEBR_MBEDTLS_ROOT}/library/rsa_alt_helpers.c"
        "${WEBR_MBEDTLS_ROOT}/library/sha1.c"
        "${WEBR_MBEDTLS_ROOT}/library/sha256.c"
        "${WEBR_MBEDTLS_ROOT}/library/sha3.c"
        "${WEBR_MBEDTLS_ROOT}/library/sha512.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_cache.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_ciphersuites.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_client.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_cookie.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_debug_helpers_generated.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_msg.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_ticket.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_tls.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_tls12_client.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_tls12_server.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_tls13_client.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_tls13_generic.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_tls13_keys.c"
        "${WEBR_MBEDTLS_ROOT}/library/ssl_tls13_server.c"
        "${WEBR_MBEDTLS_ROOT}/library/threading.c"
        "${WEBR_MBEDTLS_ROOT}/library/timing.c"
        "${WEBR_MBEDTLS_ROOT}/library/version.c"
        "${WEBR_MBEDTLS_ROOT}/library/version_features.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509_create.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509_crl.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509_crt.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509_csr.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509write.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509write_crt.c"
        "${WEBR_MBEDTLS_ROOT}/library/x509write_csr.c"
    )

    add_library(webr_mbedtls STATIC ${WEBR_MBEDTLS_SOURCES})
    target_include_directories(webr_mbedtls SYSTEM PUBLIC
        "${WEBR_MBEDTLS_ROOT}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/mbedtls_alt"
    )
    target_include_directories(webr_mbedtls PRIVATE "${WEBR_MBEDTLS_ROOT}/library")
    target_compile_definitions(webr_mbedtls PUBLIC
        "MBEDTLS_CONFIG_FILE=\"${WEBR_MBEDTLS_CFG}\""
    )
    if(MSVC)
        target_compile_options(webr_mbedtls PRIVATE /W0)
    elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(webr_mbedtls PRIVATE
            -Wno-unused-parameter
            -Wno-sign-compare
            -Wno-missing-field-initializers
            -Wno-implicit-fallthrough
            -Wno-unused-function
            -Wno-unused-but-set-variable
            -Wno-shadow
            -Wno-pedantic
        )
    endif()
    target_link_libraries(webr_mbedtls PUBLIC Threads::Threads)
    if(WIN32)
        target_link_libraries(webr_mbedtls PUBLIC ws2_32 bcrypt)
    endif()

    set(WEBR_MINIZ_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz")
    if(NOT EXISTS "${WEBR_MINIZ_ROOT}/miniz_tinfl.c")
        message(FATAL_ERROR
            "miniz sources not found at ${WEBR_MINIZ_ROOT}. "
            "Run ./scripts/fetch_deps.sh --portable first.")
    endif()

    set(WEBR_MINIZ_GEN_INC "${CMAKE_CURRENT_BINARY_DIR}/webr_miniz_inc")
    file(MAKE_DIRECTORY "${WEBR_MINIZ_GEN_INC}")
    file(WRITE "${WEBR_MINIZ_GEN_INC}/miniz_export.h"
        "#ifndef MINIZ_EXPORT\n#define MINIZ_EXPORT\n#endif\n")

    add_library(webr_miniz STATIC
        "${WEBR_MINIZ_ROOT}/miniz.c"
        "${WEBR_MINIZ_ROOT}/miniz_tinfl.c"
    )
    target_include_directories(webr_miniz SYSTEM PUBLIC
        "${WEBR_MINIZ_ROOT}"
        "${WEBR_MINIZ_GEN_INC}"
    )
    target_compile_definitions(webr_miniz PUBLIC
        MINIZ_NO_STDIO
        MINIZ_NO_TIME
        MINIZ_NO_DEFLATE_APIS
        MINIZ_NO_ARCHIVE_APIS
        MINIZ_NO_ZLIB_APIS
        MINIZ_NO_ZLIB_COMPATIBLE_NAMES
    )
    if(MSVC)
        target_compile_options(webr_miniz PRIVATE /W0)
    elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(webr_miniz PRIVATE
            -Wno-unused-parameter
            -Wno-sign-compare
            -Wno-unused-function
            -Wno-shadow
            -Wno-pedantic
        )
    endif()

    list(APPEND WEBR_NET_BACKEND_LIBS webr_mbedtls webr_miniz)
endif()

# ==============================================================================
# WebR Core Sources
# ==============================================================================
set(WEBR_BASE_SOURCES
    src/base/webr_arena.c
    src/base/webr_slab.c
    src/base/webr_buf.c
    src/base/webr_map.c
    src/base/webr_time.c
    src/base/webr_error.c
    src/base/webr_platform.c
)

set(WEBR_LOOP_SOURCES
    src/loop/webr_loop.c
)

if(WEBR_PROFILE STREQUAL "portable")
    set(WEBR_NET_TRANSPORT_SOURCE src/net/webr_net_portable.c)
else()
    set(WEBR_NET_TRANSPORT_SOURCE src/net/webr_net_curl.c)
endif()

set(WEBR_NET_SOURCES
    src/net/webr_ssrf.c
    src/net/webr_cookie.c
    src/net/webr_storage.c
    ${WEBR_NET_TRANSPORT_SOURCE}
)

set(WEBR_DOM_SOURCES
    src/dom/webr_dom.c
    src/dom/webr_minstyle.c
)

set(WEBR_SEMANTIC_SOURCES
    src/semantic/webr_accname.c
    src/semantic/webr_apir.c
    src/semantic/webr_apir_delta.c
    src/semantic/webr_extractors.c
    src/semantic/webr_gbdt.c
    src/semantic/webr_reader.c
)

set(WEBR_JS_SOURCES
    src/js/webr_js_runtime.c
    src/js/webr_js_events.c
    src/js/webr_js_dom.c
    src/js/webr_js_webapi.c
    src/js/webr_js_loader.c
)

set(WEBR_ACTION_SOURCES
    src/action/webr_locator.c
    src/action/webr_action.c
    src/action/webr_action_mode_b.c
)

set(WEBR_API_SOURCES
    src/api/webr_api.c
)

set(WEBRD_SOURCES
    src/daemon/webrd_server.c
    src/daemon/main.c
)

set(WEBR_CORE_SOURCES
    ${WEBR_BASE_SOURCES}
    ${WEBR_LOOP_SOURCES}
    ${WEBR_NET_SOURCES}
    ${WEBR_DOM_SOURCES}
    ${WEBR_SEMANTIC_SOURCES}
    ${WEBR_JS_SOURCES}
    ${WEBR_ACTION_SOURCES}
    ${WEBR_API_SOURCES}
)

set(WEBR_FEATURE_DEFS
    $<$<STREQUAL:${WEBR_PROFILE},minimal>:WEBR_PROFILE_MINIMAL=1>
    $<$<STREQUAL:${WEBR_PROFILE},portable>:WEBR_PROFILE_PORTABLE=1>
    $<$<BOOL:${WEBR_HAVE_CURL}>:WEBR_HAVE_CURL=1>
    $<$<BOOL:${WEBR_ENABLE_CJK_ENCODINGS}>:WEBR_ENABLE_CJK_ENCODINGS=1>
    $<$<BOOL:${WEBR_ENABLE_SQLITE}>:WEBR_ENABLE_SQLITE=1>
)

# ==============================================================================
# Static Library: libwebr.a (Unix/macOS) / webr_static.lib (Windows)
# ==============================================================================
add_library(webr_static STATIC ${WEBR_CORE_SOURCES})
if(WIN32)
    set_target_properties(webr_static PROPERTIES OUTPUT_NAME "webr_static")
else()
    set_target_properties(webr_static PROPERTIES OUTPUT_NAME "webr")
endif()
target_include_directories(webr_static
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(webr_static PRIVATE ${WEBR_FEATURE_DEFS})
target_compile_options(webr_static PRIVATE ${WEBR_STRICT_WARNINGS})
target_link_libraries(webr_static
    PUBLIC
        webr_lexbor
        webr_qjs
        webr_yyjson
        ${WEBR_NET_BACKEND_LIBS}
        ${WEBR_SYSTEM_LIBS}
)

# ==============================================================================
# Shared Library: libwebr.so / libwebr.dylib / webr.dll
# ==============================================================================
set(WEBR_VERSION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/webr.map")

add_library(webr_shared SHARED ${WEBR_CORE_SOURCES})
set_target_properties(webr_shared PROPERTIES
    OUTPUT_NAME "webr"
    LINK_DEPENDS "${WEBR_VERSION_SCRIPT}"
)
if(APPLE)
    set_target_properties(webr_shared PROPERTIES
        MACOSX_RPATH ON
        INSTALL_NAME_DIR "@rpath"
    )
endif()
if(WIN32 AND NOT MSVC)
    # Emit clean webr.dll (not libwebr.dll) on MinGW for consistent FFI discovery
    set_target_properties(webr_shared PROPERTIES PREFIX "")
endif()
target_include_directories(webr_shared
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(webr_shared PRIVATE
    WEBR_BUILDING_SHARED=1
    ${WEBR_FEATURE_DEFS}
)
target_compile_options(webr_shared PRIVATE ${WEBR_STRICT_WARNINGS})
target_link_libraries(webr_shared
    PRIVATE
        webr_lexbor
        webr_qjs
        webr_yyjson
        ${WEBR_NET_BACKEND_LIBS}
        ${WEBR_SYSTEM_LIBS}
)
if(UNIX AND NOT APPLE)
    target_link_options(webr_shared PRIVATE
        "-Wl,--version-script=${WEBR_VERSION_SCRIPT}"
    )
elseif(APPLE)
    set(WEBR_MACOS_EXPORT_LIST "${CMAKE_CURRENT_SOURCE_DIR}/cmake/webr_macos.exp")
    set_property(TARGET webr_shared APPEND PROPERTY LINK_DEPENDS "${WEBR_MACOS_EXPORT_LIST}")
    target_link_options(webr_shared PRIVATE
        "-Wl,-exported_symbols_list,${WEBR_MACOS_EXPORT_LIST}"
    )
endif()

# ==============================================================================
# Daemon Executable: webrd
# ==============================================================================
add_executable(webrd ${WEBRD_SOURCES})
target_include_directories(webrd PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(webrd PRIVATE ${WEBR_FEATURE_DEFS})
target_compile_options(webrd PRIVATE ${WEBR_STRICT_WARNINGS})
target_link_libraries(webrd PRIVATE webr_static)
if(WEBR_EXE_STACK_LINK_FLAGS)
    target_link_options(webrd PRIVATE ${WEBR_EXE_STACK_LINK_FLAGS})
endif()

# ==============================================================================
# Optional Self-Contained Node-API v8 Native Addon: webr_addon.node
# Statically links webr_static so npm platform packages require zero DLL/rpath
# setup and work across Node 18+/20+/22+, Bun, Electron, and Worker Threads.
# ==============================================================================
if(WEBR_BUILD_NODE_ADDON)
    set(WEBR_NODE_API_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/node-api-headers")
    set(WEBR_NODE_API_INCLUDE_DIR "${WEBR_NODE_API_ROOT}/include" CACHE PATH "Path to Node-API headers (node_api.h)")
    set(WEBR_NODE_API_DEF "${WEBR_NODE_API_ROOT}/def/node_api.def" CACHE FILEPATH "Path to node_api.def for Windows import library")

    if(NOT EXISTS "${WEBR_NODE_API_INCLUDE_DIR}/node_api.h")
        message(FATAL_ERROR
            "Node-API headers not found at ${WEBR_NODE_API_INCLUDE_DIR}/node_api.h. "
            "Run ./scripts/fetch_deps.sh --node-api (or scripts/fetch_deps.ps1 -NodeApi) first.")
    endif()

    set(WEBR_NODE_ADDON_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/bindings/node/webr_addon.c"
    )
    if(MSVC)
        list(APPEND WEBR_NODE_ADDON_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/bindings/node/win_delay_load_hook.c"
        )
    endif()

    set(WEBR_NODE_ADDON_MAP "${CMAKE_CURRENT_SOURCE_DIR}/cmake/webr_node_addon.map")
    add_library(webr_node_addon MODULE ${WEBR_NODE_ADDON_SOURCES})
    set_target_properties(webr_node_addon PROPERTIES
        PREFIX ""
        OUTPUT_NAME "webr_addon"
        SUFFIX ".node"
        LINK_DEPENDS "${WEBR_NODE_ADDON_MAP}"
    )
    target_include_directories(webr_node_addon PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${WEBR_NODE_API_INCLUDE_DIR}"
    )
    target_compile_definitions(webr_node_addon PRIVATE
        BUILDING_NODE_EXTENSION=1
        NODE_GYP_MODULE_NAME=webr_addon
        WEBR_NODE_LINK_DIRECT=1
        ${WEBR_FEATURE_DEFS}
    )
    target_compile_options(webr_node_addon PRIVATE ${WEBR_STRICT_WARNINGS})
    target_link_libraries(webr_node_addon PRIVATE webr_static)

    if(APPLE)
        target_link_options(webr_node_addon PRIVATE
            "-undefined" "dynamic_lookup"
            "-Wl,-exported_symbol,_napi_register_module_v1"
            "-Wl,-exported_symbol,_node_api_module_get_api_version_v1"
        )
    elseif(UNIX)
        target_link_options(webr_node_addon PRIVATE
            "-Wl,--version-script=${WEBR_NODE_ADDON_MAP}"
        )
    elseif(MSVC)
        if(NOT EXISTS "${WEBR_NODE_API_DEF}")
            message(FATAL_ERROR "node_api.def not found at ${WEBR_NODE_API_DEF}")
        endif()
        set(_WEBR_NODE_LIB "${CMAKE_CURRENT_BINARY_DIR}/node_api.lib")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
            set(_WEBR_LIB_MACHINE "ARM64")
        else()
            set(_WEBR_LIB_MACHINE "X64")
        endif()
        if(CMAKE_AR)
            set(_WEBR_LIB_TOOL "${CMAKE_AR}")
        else()
            find_program(_WEBR_LIB_TOOL lib REQUIRED)
        endif()
        add_custom_command(
            OUTPUT "${_WEBR_NODE_LIB}"
            COMMAND "${_WEBR_LIB_TOOL}" /nologo "/def:${WEBR_NODE_API_DEF}" "/machine:${_WEBR_LIB_MACHINE}" "/out:${_WEBR_NODE_LIB}"
            DEPENDS "${WEBR_NODE_API_DEF}"
            COMMENT "Generating Windows Node-API import library (node_api.lib)"
            VERBATIM
        )
        add_custom_target(webr_node_api_implib DEPENDS "${_WEBR_NODE_LIB}")
        add_dependencies(webr_node_addon webr_node_api_implib)
        target_link_libraries(webr_node_addon PRIVATE "${_WEBR_NODE_LIB}" delayimp.lib)
        target_link_options(webr_node_addon PRIVATE "/DELAYLOAD:NODE.EXE")
    elseif(WIN32)
        if(NOT EXISTS "${WEBR_NODE_API_DEF}")
            message(FATAL_ERROR "node_api.def not found at ${WEBR_NODE_API_DEF}")
        endif()
        find_program(_WEBR_DLLTOOL dlltool REQUIRED)
        set(_WEBR_NODE_LIB "${CMAKE_CURRENT_BINARY_DIR}/libnode_api.a")
        add_custom_command(
            OUTPUT "${_WEBR_NODE_LIB}"
            COMMAND "${_WEBR_DLLTOOL}" -d "${WEBR_NODE_API_DEF}" -l "${_WEBR_NODE_LIB}"
            DEPENDS "${WEBR_NODE_API_DEF}"
            COMMENT "Generating MinGW Node-API import library (libnode_api.a)"
            VERBATIM
        )
        add_custom_target(webr_node_api_implib DEPENDS "${_WEBR_NODE_LIB}")
        add_dependencies(webr_node_addon webr_node_api_implib)
        target_link_libraries(webr_node_addon PRIVATE "${_WEBR_NODE_LIB}")
    endif()
endif()

# ==============================================================================
# Unit & Acceptance Tests
# ==============================================================================
if(WEBR_BUILD_TESTS)
    enable_testing()

    set(WEBR_UNIT_TESTS
        test_base
        test_net
        test_dom
        test_semantic
        test_reader
    )

    foreach(_ut IN LISTS WEBR_UNIT_TESTS)
        add_executable(${_ut} "tests/unit/${_ut}.c")
        target_include_directories(${_ut} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(${_ut} PRIVATE ${WEBR_FEATURE_DEFS})
        target_compile_options(${_ut} PRIVATE ${WEBR_STRICT_WARNINGS})
        target_link_libraries(${_ut} PRIVATE webr_static)
        if(WEBR_EXE_STACK_LINK_FLAGS)
            target_link_options(${_ut} PRIVATE ${WEBR_EXE_STACK_LINK_FLAGS})
        endif()
        add_test(NAME ${_ut} COMMAND ${_ut})
    endforeach()

    # Class A End-to-End Acceptance Suite (public C11 ABI include/webr/webr.h only)
    add_executable(test_class_a tests/fixtures/test_class_a.c)
    target_include_directories(test_class_a PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(test_class_a PRIVATE ${WEBR_FEATURE_DEFS})
    target_compile_options(test_class_a PRIVATE ${WEBR_STRICT_WARNINGS})
    target_link_libraries(test_class_a PRIVATE webr_static Threads::Threads)
    if(WEBR_EXE_STACK_LINK_FLAGS)
        target_link_options(test_class_a PRIVATE ${WEBR_EXE_STACK_LINK_FLAGS})
    endif()
    add_test(NAME test_class_a COMMAND test_class_a)

    # Class B SPA & JS End-to-End Acceptance Suite (public C11 ABI include/webr/webr.h only)
    add_executable(test_class_b tests/fixtures/test_class_b.c)
    target_include_directories(test_class_b PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(test_class_b PRIVATE ${WEBR_FEATURE_DEFS})
    target_compile_options(test_class_b PRIVATE ${WEBR_STRICT_WARNINGS})
    target_link_libraries(test_class_b PRIVATE webr_static Threads::Threads)
    if(WEBR_EXE_STACK_LINK_FLAGS)
        target_link_options(test_class_b PRIVATE ${WEBR_EXE_STACK_LINK_FLAGS})
    endif()
    add_test(NAME test_class_b COMMAND test_class_b)

    # Class C Identity Relay, AIOS Governance & Tier-2 Handoff Suite (public C11 ABI only)
    add_executable(test_class_c tests/fixtures/test_class_c.c)
    target_include_directories(test_class_c PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(test_class_c PRIVATE ${WEBR_FEATURE_DEFS})
    target_compile_options(test_class_c PRIVATE ${WEBR_STRICT_WARNINGS})
    target_link_libraries(test_class_c PRIVATE webr_static Threads::Threads)
    if(WEBR_EXE_STACK_LINK_FLAGS)
        target_link_options(test_class_c PRIVATE ${WEBR_EXE_STACK_LINK_FLAGS})
    endif()
    add_test(NAME test_class_c COMMAND test_class_c)

    # webrd Daemon End-to-End Suite (HTTP/1.1 REST, RFC 6455 WS JSON-RPC, Isolation Modes)
    add_executable(test_webrd tests/fixtures/test_webrd.c)
    target_include_directories(test_webrd PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(test_webrd PRIVATE ${WEBR_STRICT_WARNINGS})
    target_link_libraries(test_webrd PRIVATE webr_static)
    if(WEBR_EXE_STACK_LINK_FLAGS)
        target_link_options(test_webrd PRIVATE ${WEBR_EXE_STACK_LINK_FLAGS})
    endif()
    add_test(NAME test_webrd COMMAND test_webrd $<TARGET_FILE:webrd>)

    # AIOS Host Integration Reference Example
    add_executable(aios_host_example examples/aios_host_example.c)
    target_compile_definitions(aios_host_example PRIVATE ${WEBR_FEATURE_DEFS})
    target_compile_options(aios_host_example PRIVATE ${WEBR_STRICT_WARNINGS})
    target_link_libraries(aios_host_example PRIVATE webr_static)
    if(WEBR_EXE_STACK_LINK_FLAGS)
        target_link_options(aios_host_example PRIVATE ${WEBR_EXE_STACK_LINK_FLAGS})
    endif()
endif()
