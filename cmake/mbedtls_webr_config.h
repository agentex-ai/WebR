/* ==========================================================================
 * WebR Minimal Mbed TLS 3.6.x Configuration (WEBR_PROFILE=portable)
 *
 * Tightly trimmed modern HTTPS client profile (TLS 1.2 + TLS 1.3):
 *   - Key exchange: ECDHE-RSA, ECDHE-ECDSA (TLS 1.2); Ephemeral ECDHE (TLS 1.3)
 *   - AEAD ciphers: AES-128/256-GCM, ChaCha20-Poly1305
 *   - Curves: X25519, secp256r1 (P-256), secp384r1 (P-384)
 *   - Signatures / Hashes: RSA (PKCS#1 v1.5 & PSS v2.1), ECDSA, SHA-256/384/512
 *   - X.509 PEM/DER certificate chain validation with system CA bundle I/O
 *
 * Explicitly omits server mode, debug/error string tables, self-tests,
 * legacy ciphers/hashes (SHA-1, MD5, DES, 3DES, CBC, Camellia, ARIA),
 * and large ROM AES lookup tables to keep stripped footprint minimal.
 * ========================================================================== */

#ifndef WEBR_MBEDTLS_CONFIG_H
#define WEBR_MBEDTLS_CONFIG_H

/* System & Platform Support */
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_FS_IO
#define MBEDTLS_NET_C
#define MBEDTLS_TIMING_C
#define MBEDTLS_THREADING_C
#if defined(_WIN32)
#  define MBEDTLS_THREADING_ALT
#else
#  define MBEDTLS_THREADING_PTHREAD
#endif

/* Entropy & DRBG */
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C

/* TLS Client Core (TLS 1.2 + TLS 1.3) */
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_ALPN
#define MBEDTLS_SSL_SESSION_TICKETS
#define MBEDTLS_SSL_MAX_FRAGMENT_LENGTH

/* TLS 1.2 Modern Forward-Secret Key Exchanges */
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

/* PSA Crypto Core (required for TLS 1.3; auto-trimmed via config_psa.h) */
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_HKDF_C

/* Symmetric Ciphers & AEAD (Size-Optimized AES) */
#define MBEDTLS_CIPHER_C
#define MBEDTLS_AES_C
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C

/* Cryptographic Hashes (SHA-2 family only; no MD5/SHA-1) */
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C

/* Elliptic Curves & Asymmetric Cryptography */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21

/* ASN.1, OID, Public Key & X.509 Certificate Parsing */
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_BASE64_C

/* Keep TLS ciphersuites strictly modern AEAD */
#define MBEDTLS_SSL_CIPHERSUITES                               \
    MBEDTLS_TLS1_3_AES_128_GCM_SHA256,                         \
    MBEDTLS_TLS1_3_AES_256_GCM_SHA384,                         \
    MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,                   \
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,           \
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,             \
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,           \
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,             \
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,     \
    MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256

/* Size optimizations */
#define MBEDTLS_SHA256_SMALLER
#define MBEDTLS_SHA512_SMALLER

#endif /* WEBR_MBEDTLS_CONFIG_H */
