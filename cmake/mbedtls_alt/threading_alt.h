#ifndef WEBR_MBEDTLS_THREADING_ALT_H
#define WEBR_MBEDTLS_THREADING_ALT_H

/* Windows SRWLOCK-backed Mbed TLS mutex (pointer-sized, zero heap alloc) */
typedef struct mbedtls_threading_mutex_t {
    void *lock;
    char  is_valid;
} mbedtls_threading_mutex_t;

#endif /* WEBR_MBEDTLS_THREADING_ALT_H */
