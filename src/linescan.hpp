// Fast line splitting: one pass over the bytes that finds every line
// delimiter (and any NUL byte) with SIMD compares - AVX2 when the CPU has
// it (runtime dispatch), SSE2 otherwise, memchr on other architectures.
// Much cheaper than one memchr() call per line for short lines.
#pragma once
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define PARSORT_X86 1
#endif

namespace parsort {

inline bool cpu_has_avx2() {
#ifdef PARSORT_X86
    static const bool v = __builtin_cpu_supports("avx2");
    return v;
#else
    return false;
#endif
}

namespace linescan_detail {

// Calls f(start, end) for every line [start, end) of base[from, n), where
// base[end] == eol; a final line without delimiter is not reported (the
// caller guarantees blocks end with eol, or handles the tail).  Returns
// true if a NUL byte was seen (only checked when eol != '\0').
template <typename F>
inline size_t scalar(const char* base, size_t from, size_t n, size_t start, char eol, bool& nul, F& f) {
    for (size_t i = from; i < n; ++i) {
        char c = base[i];
        if (c == eol) { f(start, i); start = i + 1; }
        else if (c == '\0') nul = true;
    }
    return start;
}

#ifdef PARSORT_X86
template <typename F>
__attribute__((target("avx2"))) bool scan_avx2(const char* base, size_t n, char eol, F& f) {
    const __m256i ve = _mm256_set1_epi8(eol), vz = _mm256_setzero_si256();
    const bool chk = eol != '\0';
    bool nul = false;
    size_t start = 0, i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(base + i));
        uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, ve));
        if (chk && _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vz))) nul = true;
        while (m) {
            size_t e = i + (size_t)__builtin_ctz(m);
            m &= m - 1;
            f(start, e);
            start = e + 1;
        }
    }
    scalar(base, i, n, start, eol, nul, f);
    return chk && nul;
}

template <typename F>
bool scan_sse2(const char* base, size_t n, char eol, F& f) {
    const __m128i ve = _mm_set1_epi8(eol), vz = _mm_setzero_si128();
    const bool chk = eol != '\0';
    bool nul = false;
    size_t start = 0, i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i*)(base + i));
        uint32_t m = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, ve));
        if (chk && _mm_movemask_epi8(_mm_cmpeq_epi8(v, vz))) nul = true;
        while (m) {
            size_t e = i + (size_t)__builtin_ctz(m);
            m &= m - 1;
            f(start, e);
            start = e + 1;
        }
    }
    scalar(base, i, n, start, eol, nul, f);
    return chk && nul;
}
#endif

template <typename F>
bool scan_memchr(const char* base, size_t n, char eol, F& f) {
    bool nul = false;
    size_t p = 0;
    while (p < n) {
        const char* e = (const char*)memchr(base + p, eol, n - p);
        if (!e) break;
        if (eol != '\0' && memchr(base + p, '\0', (size_t)(e - (base + p)))) nul = true;
        f(p, (size_t)(e - base));
        p = (size_t)(e - base) + 1;
    }
    return nul;
}

} // namespace linescan_detail

// number of EOL bytes in base[0, n) (popcount of SIMD compare masks)
#ifdef PARSORT_X86
__attribute__((target("avx2,popcnt"))) inline size_t count_eol_avx2(const char* base, size_t n, char eol) {
    const __m256i ve = _mm256_set1_epi8(eol);
    size_t c = 0, i = 0;
    for (; i + 32 <= n; i += 32)
        c += (size_t)__builtin_popcount((uint32_t)_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i*)(base + i)), ve)));
    for (; i < n; ++i) c += base[i] == eol;
    return c;
}
#endif
inline size_t count_eol(const char* base, size_t n, char eol) {
#ifdef PARSORT_X86
    if (cpu_has_avx2() && !getenv("PARSORT_SCAN")) return count_eol_avx2(base, n, eol);
#endif
    size_t c = 0;
    for (const char* p = base; (p = (const char*)memchr(p, eol, (size_t)(base + n - p))); ++p) ++c;
    return c;
}

// f(start, end) for each delimited line of base[0, n); returns "NUL seen".
// f may write base[end] (it has already been scanned).
template <typename F>
inline bool scan_lines(const char* base, size_t n, char eol, F&& f) {
#ifdef PARSORT_X86
    static const int mode = [] {
        const char* e = getenv("PARSORT_SCAN");   // avx2 | sse2 | memchr (testing)
        if (e && !strcmp(e, "memchr")) return 0;
        if (e && !strcmp(e, "sse2")) return 1;
        return cpu_has_avx2() ? 2 : 1;
    }();
    if (mode == 2) return linescan_detail::scan_avx2(base, n, eol, f);
    if (mode == 1) return linescan_detail::scan_sse2(base, n, eol, f);
#endif
    return linescan_detail::scan_memchr(base, n, eol, f);
}

} // namespace parsort
