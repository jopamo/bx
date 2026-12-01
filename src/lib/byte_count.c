#include <stddef.h>
#include <stdint.h>

#include "lib/byte_count.h"
#include "lib/byte_count_internal.h"

#if !defined(BX_BYTE_COUNT_DISABLE_SIMD) && defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define BX_BYTE_COUNT_AVX2 1
#include <immintrin.h>
#include "lib/x86_probe.h"

__attribute__((target("avx2,popcnt")))
static uint64_t bx_count_avx2(const uint8_t* data, size_t len, uint8_t target) {
    const __m256i needle = _mm256_set1_epi8((char)target);
    uint64_t count = 0;
    for (size_t i = 0; i < len; i += 32) {
        __m256i bytes = _mm256_loadu_si256((const __m256i*)(data + i));
        unsigned mask = (unsigned)_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, needle));
        count += (unsigned)__builtin_popcount(mask);
    }
    return count;
}
#endif

uint64_t bx_byte_count(const uint8_t* data, size_t len, uint8_t target) {
    uint64_t count = 0u;
    size_t consumed = 0;
#if defined(BX_BYTE_COUNT_AVX2)
    if (len >= 32) {
        const struct bx_x86_probe* probe = bx_x86_probe_get();
        if ((probe->leaf1_ecx & (1u << 23)) != 0 && bx_x86_probe_has_avx2(probe)) {
            consumed = len - len % 32;
            count = bx_count_avx2(data, consumed, target);
        }
    }
#elif defined(__aarch64__)
    consumed = bx_byte_count_arm64(data, len, target, &count);
#endif
    for (size_t i = consumed; i < len; i++) {
        count += data[i] == target;
    }
    return count;
}
