// extsort.hpp - external sort (data larger than the memory budget), -m and -c.
#pragma once
#include "options.hpp"

namespace parsort {

// GNU sort's default_sort_size(): min(avail RAM or total/8, 3/4 total,
// rlimits/2), at least MIN_SORT_SIZE.
size_t default_sort_size();

// Sort OPT.files to the output.  Uses the in-memory path when the input fits
// in the budget, otherwise the external bucket sort (see docs/plan-parsort.md):
//   phase 1: read chunks of ~budget/2, sort each with all threads, cut it at
//            splitters (taken from the first chunk) into bucket pieces, written
//            sequentially to temporary files (optionally compressed);
//   phase 2: for bucket 0,1,2,...: read its pieces sequentially, sort/merge
//            them, append to the output.  Buckets that do not fit in memory are
//            merged from their sorted pieces (multi-level, --batch-size).
void sort_files(const Options& opt, int P);

// -m: merge already sorted inputs (multi-level if more than --batch-size).
void merge_files(const Options& opt, int P);

// -c / -C (streaming).  Returns true if ordered.
bool check_file(const std::string& file, char checkonly);

} // namespace parsort
