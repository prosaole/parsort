// engine.cpp - sort engine selection.
//
//  1. zero-copy: C collation, no keys, no NUL inside lines -> the lines in
//     the input buffer already are NUL-terminated C strings; pS5 (tlx,
//     Bingmann's parallel super scalar string sample sort) sorts the pointers.
//  2. normalized keys: every line gets a memcmp-sortable key (keyenc.hpp),
//     pS5 sorts the keys, the input index stored in front of the key maps
//     back to the line.
//  3. comparator mode: stable parallel multiway mergesort with GNU compare()
//     (-V, -R, locale keys with embedded NULs, or PARSORT_ENGINE=compare).
#include "engine.hpp"
#include "keyenc.hpp"
#include "psort.hpp"

#include <tlx/sort/strings.hpp>
#include <tlx/sort/strings_parallel.hpp>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <omp.h>

namespace parsort {

// Sort C strings (byte order).  Two strategies, both from Bingmann's string
// sorting work as packaged in tlx:
//   ps5  : parallel super scalar string sample sort (best with many cores)
//   runs : P runs sorted by the sequential tlx string sorter (radix/mkqs) in
//          parallel, then a parallel multiway merge with exact splitting
//          (less overhead than pS5 on few cores).
// PARSORT_PSS=ps5|runs overrides the automatic choice.
static void pss_sort(unsigned char** strs, size_t n, int P) {
    if (P <= 1 || n < 4096) { tlx::sort_strings(strs, n); return; }
    const char* e = getenv("PARSORT_PSS");
    bool ps5 = e ? strcmp(e, "ps5") == 0 : true;   // runs+merge lost on zipf/urls (bench 2026-12-19)
    if (ps5) {
        tlx::sort_strings_detail::ps5_num_threads() = (size_t)P;
        tlx::sort_strings_parallel(strs, n);
    } else {
        // runs: sequential tlx string sort per run (parallel over runs) ...
        double T0 = omp_get_wtime();
        std::vector<size_t> rb(P + 1);
        for (int k = 0; k <= P; ++k) rb[k] = n * (size_t)k / (size_t)P;
#pragma omp parallel for num_threads(P) schedule(static, 1)
        for (int k = 0; k < P; ++k) tlx::sort_strings(strs + rb[k], rb[k + 1] - rb[k]);
        // ... then merge (pointer + cached 8-byte big-endian prefix: avoids most
        // cache misses on the string bodies during the merge)
        double T1 = omp_get_wtime();
        struct SP { uint64_t key; unsigned char* p; };
        fvec<SP> sp(n);
#pragma omp parallel for num_threads(P) schedule(static)
        for (size_t i = 0; i < n; ++i) {
            const unsigned char* q = strs[i];
            uint64_t k = 0;
            int j = 0;
            for (; j < 8 && q[j]; ++j) k = (k << 8) | q[j];
            k <<= 8 * (8 - j);
            sp[i] = SP{k, strs[i]};
        }
        double T2 = omp_get_wtime();
        parallel_sort_runs_merge(sp.data(), n,
            [](const SP& x, const SP& y) {
                if (x.key != y.key) return x.key < y.key ? -1 : 1;
                return strcmp((const char*)x.p, (const char*)y.p);
            },
            [](SP*, SP*) {}, P, /*presorted_runs=*/true);
#pragma omp parallel for num_threads(P) schedule(static)
        for (size_t i = 0; i < n; ++i) strs[i] = sp[i].p;
        if (getenv("PARSORT_VERBOSE"))
            fprintf(stderr, "parsort: runs=%.3f prefix=%.3f merge=%.3f\n", T1 - T0, T2 - T1, omp_get_wtime() - T2);
    }
}

static bool sort_zero_copy(InputData& in, int P) {
    LineVec& L = in.lines;
    const size_t n = L.size();
    if (in.has_nul) return false;
    double T0 = omp_get_wtime();
    fvec<unsigned char*> ptr(n);
#pragma omp parallel for num_threads(P) schedule(static)
    for (size_t i = 0; i < n; ++i) ptr[i] = (unsigned char*)L[i].text;
    double T1 = omp_get_wtime();
    pss_sort(ptr.data(), n, P);
    double T2 = omp_get_wtime();
    const bool rev = g_cfg.reverse;
#pragma omp parallel for num_threads(P) schedule(static)
    for (size_t i = 0; i < n; ++i) {
        const char* t = (const char*)ptr[rev ? n - 1 - i : i];
        L[i] = Line{t, strlen(t), nullptr, nullptr};
    }
    if (getenv("PARSORT_VERBOSE"))
        fprintf(stderr, "parsort: zero-copy prep=%.3f strsort=%.3f rebuild=%.3f\n", T1 - T0, T2 - T1, omp_get_wtime() - T2);
    return true;
}

static bool sort_keys(InputData& in, int P) {
    LineVec& L = in.lines;
    const size_t n = L.size();
    double E0 = omp_get_wtime();
    std::vector<std::string> arena(P);
    std::vector<std::vector<size_t>> offs(P);
    std::vector<size_t> lo(P + 1);
    for (int t = 0; t <= P; ++t) lo[t] = n * (size_t)t / (size_t)P;
    std::atomic<bool> fail{false};
#pragma omp parallel for num_threads(P) schedule(static, 1)
    for (int t = 0; t < P; ++t) {
        // thread-local containers (avoid false sharing on the size fields)
        std::string a;
        std::vector<size_t> o;
        o.reserve(lo[t + 1] - lo[t]);
        size_t est = 0;
        for (size_t i = lo[t]; i < lo[t + 1]; ++i) est += L[i].len;
        a.reserve(est + est / 4 + (lo[t + 1] - lo[t]) * (32 + 8 * g_cfg.keys.size()));
        for (size_t i = lo[t]; i < lo[t + 1] && !fail; ++i) {
            uint64_t idx = i;
            a.append((const char*)&idx, sizeof idx);      // index in front of the key
            o.push_back(a.size());
            if (!encode_line(L[i], i, a)) fail = true;
        }
        arena[t] = std::move(a);
        offs[t] = std::move(o);
    }
    if (fail) return false;
    double E1 = omp_get_wtime();
    fvec<unsigned char*> ptr(n);
#pragma omp parallel for num_threads(P) schedule(static, 1)
    for (int t = 0; t < P; ++t)
        for (size_t i = lo[t]; i < lo[t + 1]; ++i)
            ptr[i] = (unsigned char*)arena[t].data() + offs[t][i - lo[t]];
    offs.clear(); offs.shrink_to_fit();
    pss_sort(ptr.data(), n, P);
    LineVec sorted(n);
    fvec<uint64_t> order(n);
#pragma omp parallel for num_threads(P) schedule(static)
    for (size_t i = 0; i < n; ++i) {
        uint64_t idx;
        memcpy(&idx, ptr[i] - sizeof idx, sizeof idx);
        order[i] = idx;
        sorted[i] = L[idx];
    }
    if (g_cfg.hard_LC_COLLATE) {
        // glibc's strxfrm() and strcoll() disagree for some strings (e.g. with
        // IGNOREd punctuation such as "12,-nan" vs "12nan").  GNU sort uses
        // strcoll(), so verify the result with the real comparator (parallel,
        // n-1 comparisons) and fall back to the comparator mode if needed.
        std::atomic<bool> bad{false};
#pragma omp parallel for num_threads(P) schedule(static)
        for (size_t i = 1; i < n; ++i) {
            if (bad.load(std::memory_order_relaxed)) continue;
            int c = compare(sorted[i - 1], sorted[i]);
            if (c > 0 || (c == 0 && order[i - 1] > order[i])) bad = true;
        }
        if (bad) {
            if (getenv("PARSORT_VERBOSE"))
                fprintf(stderr, "parsort: strxfrm order differs from strcoll; using comparator mode\n");
            return false;
        }
    }
    L.swap(sorted);
    if (getenv("PARSORT_VERBOSE"))
        fprintf(stderr, "parsort: encode=%.3f sort+map=%.3f\n", E1 - E0, omp_get_wtime() - E1);
    return true;
}

const char* sort_lines(InputData& in, int P) {
    const char* forced = getenv("PARSORT_ENGINE");   // test/benchmark hook
    std::string f = forced ? forced : "";
    if (f == "none") return "none";   // benchmark hook: read + write only (I/O baseline)
    if (in.lines.size() > 1 && f != "compare") {
        if (keyenc_supported()) {
            if (keyenc_whole_line_bytes() && f != "keys" && sort_zero_copy(in, P)) return "zero-copy";
            if (sort_keys(in, P)) return "keys";
        }
    }
    parallel_stable_sort(in.lines.data(), in.lines.size(),
                         [](const Line& a, const Line& b) { return compare(a, b); }, P);
    return "compare";
}

} // namespace parsort
