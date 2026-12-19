// psort.hpp - stable parallel sort with a comparator, without a serial final merge.
//
// Algorithm (parallel multiway mergesort with exact, stable splitting):
//   1. split the array into P runs, std::stable_sort each run in parallel;
//   2. choose P-1 splitters from a regular sample of the sorted runs; elements are
//      ordered by the tuple (value, run, position), so splitting is exact and
//      stable even with many duplicates;
//   3. for every splitter and run, binary-search the split position;
//   4. thread j merges its P sub-ranges (one per run) with a tournament heap
//      (ties -> lower run first, so stability is preserved) directly into its own
//      slice of the output array (offset = sum of split positions).
// No step touches all n elements on one thread.
#pragma once
#include <algorithm>
#include <cstddef>
#include <vector>
#include <omp.h>
#include "compare.hpp"

namespace parsort {

// CMP3(x, y) returns <0, 0, >0 (three-way comparison).
// RUNSORT(first, last) sorts one run (stably w.r.t. CMP3) on the calling thread.
template <typename T, typename Cmp3, typename RunSort>
void parallel_sort_runs_merge(T* a, size_t n, Cmp3 cmp, RunSort runsort, int P,
                              bool presorted_runs = false) {
    // presorted_runs: the caller already sorted the P runs [n*k/P, n*(k+1)/P).
    auto less = [&](const T& x, const T& y) { return cmp(x, y) < 0; };
    const size_t MIN_PER_THREAD = g_tiny_chunks ? 1 : (1u << 13);
    if (P > 1 && !presorted_runs && n / MIN_PER_THREAD < (size_t)P) P = (int)std::max<size_t>(1, n / MIN_PER_THREAD);
    if (P <= 1) {
        runsort(a, a + n);
        return;
    }

    // 1. runs
    std::vector<size_t> rb(P + 1);
    for (int k = 0; k <= P; ++k) rb[k] = n * (size_t)k / (size_t)P;
#pragma omp parallel for num_threads(P) schedule(static, 1)
    for (int k = 0; k < P; ++k)
        if (!presorted_runs) runsort(a + rb[k], a + rb[k + 1]);

    // tuple order: (value, run, index)
    struct Ref { int run; size_t idx; };
    auto tuple_less = [&](const Ref& x, const Ref& y) {
        int c = cmp(a[x.idx], a[y.idx]);
        if (c) return c < 0;
        return x.run != y.run ? x.run < y.run : x.idx < y.idx;
    };

    // 2. sample + splitters
    const int OVERSAMPLE = 32;
    std::vector<Ref> sample;
    sample.reserve((size_t)P * OVERSAMPLE);
    for (int k = 0; k < P; ++k) {
        size_t len = rb[k + 1] - rb[k];
        for (int s = 0; s < OVERSAMPLE; ++s)
            sample.push_back({k, rb[k] + (len * (2 * (size_t)s + 1)) / (2 * OVERSAMPLE)});
    }
    std::sort(sample.begin(), sample.end(), tuple_less);
    std::vector<Ref> splitter(P - 1);
    for (int j = 1; j < P; ++j) splitter[j - 1] = sample[(size_t)j * sample.size() / P];

    // 3. split positions pos[j][k], j = 0..P (row 0 = run start, row P = run end)
    std::vector<size_t> pos((size_t)(P + 1) * P);
    auto POS = [&](int j, int k) -> size_t& { return pos[(size_t)j * P + k]; };
    for (int k = 0; k < P; ++k) { POS(0, k) = rb[k]; POS(P, k) = rb[k + 1]; }
#pragma omp parallel for num_threads(P) schedule(dynamic, 1) collapse(2)
    for (int j = 1; j < P; ++j)
        for (int k = 0; k < P; ++k) {
            const Ref& sp = splitter[j - 1];
            size_t lo = rb[k], hi = rb[k + 1];
            while (lo < hi) {   // first element of run k that is not tuple-less than sp
                size_t mid = lo + (hi - lo) / 2;
                if (tuple_less(Ref{k, mid}, sp)) lo = mid + 1; else hi = mid;
            }
            POS(j, k) = lo;
        }

    // 4. merge each output part independently
    std::vector<T> out(n);
    std::vector<size_t> obeg(P + 1, 0);
    for (int j = 0; j < P; ++j) {
        size_t s = 0;
        for (int k = 0; k < P; ++k) s += POS(j + 1, k) - POS(j, k);
        obeg[j + 1] = obeg[j] + s;
    }
#pragma omp parallel for num_threads(P) schedule(dynamic, 1)
    for (int j = 0; j < P; ++j) {
        struct Cur { size_t i, end; int run; };
        std::vector<Cur> heap;
        for (int k = 0; k < P; ++k)
            if (POS(j, k) < POS(j + 1, k)) heap.push_back({POS(j, k), POS(j + 1, k), k});
        // min-heap; "greater" means lower priority. Ties: lower run wins.
        auto gt = [&](const Cur& x, const Cur& y) {
            int c = cmp(a[x.i], a[y.i]);
            if (c) return c > 0;
            return x.run > y.run;
        };
        std::make_heap(heap.begin(), heap.end(), gt);
        T* o = out.data() + obeg[j];
        while (!heap.empty()) {
            std::pop_heap(heap.begin(), heap.end(), gt);
            Cur& c = heap.back();
            *o++ = a[c.i++];
            if (c.i < c.end) std::push_heap(heap.begin(), heap.end(), gt);
            else heap.pop_back();
        }
    }
#pragma omp parallel for num_threads(P) schedule(static)
    for (int j = 0; j < P; ++j)
        std::copy(out.begin() + obeg[j], out.begin() + obeg[j + 1], a + obeg[j]);
}



template <typename T, typename Cmp3>
void parallel_stable_sort(T* a, size_t n, Cmp3 cmp, int P) {
    parallel_sort_runs_merge(a, n, cmp,
        [&](T* f, T* l) { std::stable_sort(f, l, [&](const T& x, const T& y) { return cmp(x, y) < 0; }); }, P);
}

} // namespace parsort
