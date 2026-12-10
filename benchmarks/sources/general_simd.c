#include <immintrin.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef const unsigned char *(*FindByte)(const unsigned char *, int, size_t);
typedef int64_t (*Fallback)(const unsigned char *, int64_t, int64_t, int64_t *, FindByte);

static inline uint64_t word_at(const unsigned char *p) {
    uint64_t word;
    memcpy(&word, p, sizeof word);
    return word;
}

static inline unsigned field_width(uint32_t bad, unsigned offset) {
    return (unsigned)__builtin_ctz((bad >> offset) | 128);
}

static inline void add_row(int64_t *groups, uint32_t account, uint32_t magnitude,
                           uint32_t price, int negative) {
    int64_t quantity = negative ? -(int64_t)magnitude : magnitude;
    int64_t *slot = groups + account * 3;
    ++slot[0];
    slot[1] += quantity;
    slot[2] += quantity * price;
}

#ifdef GENERAL_SIMD_VBMI
#define GENERAL_SIMD_TARGET "avx2,avx512bw,avx512vbmi,avx512vl"
#else
#define GENERAL_SIMD_TARGET "avx2"
#endif

#ifdef GENERAL_SIMD_BATCH2
typedef struct {
    unsigned a, q, n, q0, p0;
    int negative;
} RowFields;

static inline int scan_row(const unsigned char *p, uint32_t bad, unsigned lf, RowFields *row) {
    unsigned a = field_width(bad, 0);
    if (!a || p[a] != ',') return 0;
    unsigned q0 = a + 1;
    int negative = p[q0] == '-';
    q0 += negative;
    unsigned q = field_width(bad, q0);
    if (!q || p[q0 + q] != ',') return 0;
    unsigned p0 = q0 + q + 1;
    unsigned n = field_width(bad, p0);
    if (!n) return 0;
    unsigned end = p0 + n;
    if (end != lf && (end + 1 != lf || p[end] != '\r')) return 0;
    *row = (RowFields){a, q, n, q0, p0, negative};
    return 1;
}

__attribute__((target(GENERAL_SIMD_TARGET)))
static inline unsigned decode_pair(const unsigned char *p, int64_t *groups) {
    __m512i bytes = _mm512_loadu_si512(p);
    uint64_t lf = _mm512_cmpeq_epi8_mask(bytes, _mm512_set1_epi8('\n'));
    if (!lf) return 0;
    unsigned first = (unsigned)__builtin_ctzll(lf) + 1;
    lf &= lf - 1;
    if (!lf) return 0;
    unsigned total = (unsigned)__builtin_ctzll(lf) + 1;
    if (first < 6 || first > 26 || total - first < 6 || total - first > 26) return 0;

    __m512i digits = _mm512_sub_epi8(bytes, _mm512_set1_epi8('0'));
    uint64_t bad = _mm512_cmp_epu8_mask(digits, _mm512_set1_epi8(9), _MM_CMPINT_GT);
    RowFields r0, r1;
    if (!scan_row(p, (uint32_t)bad, first - 1, &r0) ||
        !scan_row(p + first, (uint32_t)(bad >> first), total - first - 1, &r1)) return 0;

    const int64_t odd = INT64_C(0x0808080808080808);
    const __m512i replicate = _mm512_set_epi64(odd, 0, odd, 0, odd, 0, odd, 0);
    __m512i offsets = _mm512_set_epi64(0, first + r1.p0, first + r1.q0, first, 0, r0.p0, r0.q0, 0);
    __m512i lengths = _mm512_set_epi64(0, r1.n, r1.q, r1.a, 0, r0.n, r0.q, r0.a);
    __m512i starts = _mm512_shuffle_epi8(offsets, replicate);
    __m512i ends = _mm512_shuffle_epi8(_mm512_add_epi8(offsets, lengths), replicate);
    // negative indices are leading padding, not bytes from the preceding field
    __m512i lanes = _mm512_add_epi8(ends, _mm512_set1_epi64((int64_t)UINT64_C(0xfffefdfcfbfaf9f8)));
    __mmask64 keep = _mm512_cmp_epi8_mask(lanes, starts, _MM_CMPINT_GE);
    __m512i fields = _mm512_maskz_permutexvar_epi8(keep, lanes, digits);
    __m512i pairs = _mm512_maddubs_epi16(fields, _mm512_set1_epi16(0x010a));
    __m512i quads = _mm512_madd_epi16(pairs, _mm512_set1_epi32(0x00010064));
    __m512i prices = _mm512_shuffle_i32x4(quads, quads, _MM_SHUFFLE(3, 3, 1, 1));
    __m512i packed = _mm512_packus_epi32(quads, prices);
    __m512i sums = _mm512_madd_epi16(packed, _mm512_set1_epi32(0x00012710));
    __m512i bounds = _mm512_set4_epi32(0, 1000000, 10000, 65535);
    if (_mm512_mask_cmp_epu32_mask(0x0707, sums, bounds, _MM_CMPINT_GT)) return 0;
    __m128i v0 = _mm512_castsi512_si128(sums);
    __m128i v1 = _mm512_extracti32x4_epi32(sums, 2);
    add_row(groups, _mm_cvtsi128_si32(v0), _mm_extract_epi32(v0, 1), _mm_extract_epi32(v0, 2), r0.negative);
    add_row(groups, _mm_cvtsi128_si32(v1), _mm_extract_epi32(v1, 1), _mm_extract_epi32(v1, 2), r1.negative);
    return total;
}
#endif

__declspec(dllexport) int64_t general_simd_supported(void) {
#ifdef GENERAL_SIMD_VBMI
    return __builtin_cpu_supports("avx512vbmi") && __builtin_cpu_supports("avx512vl") &&
           __builtin_cpu_supports("avx512bw");
#else
    return 1;
#endif
}

/* the caller checks avx2 and passes a nul-free chunk */
__declspec(dllexport) __attribute__((target(GENERAL_SIMD_TARGET)))
int64_t aggregate_simd(const unsigned char *data, int64_t lo, int64_t limit,
                       int64_t *groups, FindByte find, Fallback fallback) {
    int64_t i = lo, rejected = 0;
    while (limit - i >= 32) {
        const unsigned char *p = data + i;
#ifdef GENERAL_SIMD_BATCH2
        if (limit - i >= 64) {
            unsigned consumed = decode_pair(p, groups);
            if (consumed) {
                i += consumed;
                continue;
            }
        }
#endif
        __m256i bytes = _mm256_loadu_si256((const __m256i *)p);
        __m256i digits = _mm256_sub_epi8(bytes, _mm256_set1_epi8('0'));
        uint32_t bad = ~(uint32_t)_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(digits, _mm256_min_epu8(digits, _mm256_set1_epi8(9))));

        unsigned a = field_width(bad, 0);
        if (!a || p[a] != ',') goto slow;
        unsigned q0 = a + 1;
        int negative = p[q0] == '-';
        q0 += negative;
        unsigned q = field_width(bad, q0);
        if (!q || p[q0 + q] != ',') goto slow;
        unsigned p0 = q0 + q + 1;
        unsigned n = field_width(bad, p0);
        if (!n) goto slow;
        unsigned end = p0 + n;
        if (p[end] == '\r' && p[end + 1] == '\n') ++end;
        if (p[end] != '\n') goto slow;

#ifdef GENERAL_SIMD_VBMI
        const uint64_t broadcast = UINT64_C(0x0101010101010101);
        __m256i offsets = _mm256_setr_epi64x(0, q0 * broadcast, p0 * broadcast, 0);
        __m256i lanes = _mm256_add_epi8(offsets, _mm256_set1_epi64x(0x0706050403020100));
        __m256i fields = _mm256_permutexvar_epi8(lanes, digits);
#else
        __m256i fields = _mm256_setr_epi64x((long long)word_at(p), (long long)word_at(p + q0),
                                             (long long)word_at(p + p0), 0);
        fields = _mm256_and_si256(fields, _mm256_set1_epi8(15));
#endif
        fields = _mm256_sllv_epi64(fields, _mm256_setr_epi64x(64 - 8 * a, 64 - 8 * q, 64 - 8 * n, 0));
        __m256i pairs = _mm256_maddubs_epi16(fields, _mm256_set1_epi16(0x010a));
        __m256i quads = _mm256_madd_epi16(pairs, _mm256_set1_epi32(0x00010064));
        __m256i packed = _mm256_packus_epi32(quads, _mm256_setzero_si256());
        __m256i sums = _mm256_madd_epi16(packed, _mm256_set1_epi32(0x00012710));
        uint32_t account = (uint32_t)_mm256_extract_epi32(sums, 0);
        uint32_t magnitude = (uint32_t)_mm256_extract_epi32(sums, 1);
        uint32_t price = (uint32_t)_mm256_extract_epi32(sums, 4);
        if (account >= 65536 || magnitude > 10000 || price > 1000000) goto slow;

        add_row(groups, account, magnitude, price, negative);
        i += end + 1;
        continue;

    slow: {
#ifdef GENERAL_SIMD_REJECT_INLINE
        /* every valid row fits in 26 bytes, so a failed scan proves rejection */
        uint32_t lf = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('\n')));
        if (lf) {
            ++rejected;
            i += __builtin_ctz(lf) + 1;
            continue;
        }
#endif
        const unsigned char *newline = find(p, '\n', (size_t)(limit - i));
        int64_t next = newline ? (int64_t)(newline - data) + 1 : limit;
        rejected += fallback(data, i, next, groups, find);
        i = next;
    }
    }
    return rejected + fallback(data, i, limit, groups, find);
}
