#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "webr_base.h"

#include <time.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

uint64_t webr_now_us(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq;
    LARGE_INTEGER counter;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) {
        return 0;
    }
    QueryPerformanceCounter(&counter);
    uint64_t f   = (uint64_t)freq.QuadPart;
    uint64_t c   = (uint64_t)counter.QuadPart;
    uint64_t sec = c / f;
    uint64_t rem = c % f;
    return sec * 1000000ULL + (rem * 1000000ULL) / f;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
#endif
}

uint64_t webr_now_ms(void) {
    return webr_now_us() / 1000ULL;
}

double webr_now_coarsened_ms(uint64_t origin_us) {
    uint64_t now   = webr_now_us();
    uint64_t delta = (now >= origin_us) ? (now - origin_us) : 0ULL;
    /* Coarsen to 100 us buckets to mitigate high-resolution timing side channels */
    uint64_t coarsened_us = (delta / 100ULL) * 100ULL;
    return (double)coarsened_us / 1000.0;
}

int64_t webr_wall_sec(void) {
#if defined(_WIN32)
    return (int64_t)time(NULL);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return (int64_t)time(NULL);
    }
    return (int64_t)ts.tv_sec;
#endif
}
