// main.cpp - parsort: GNU sort compatible command line front end.
//
// Option handling follows GNU coreutils src/sort.c (GPLv3+).
// M0: single-threaded reference path (std::stable_sort with the ported GNU
// compare()).  Later milestones replace the sort/IO engine, not the semantics.
#include "compare.hpp"
#include "options.hpp"
#include "io.hpp"
#include "engine.hpp"
#include "extsort.hpp"
#include "phase.hpp"
#include "tmpfiles.hpp"
#include <string>
#include <omp.h>
#include <thread>

#include <algorithm>
#include <cerrno>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

using namespace parsort;

static bool hard_locale(int category) {
    const char* name = setlocale(category, nullptr);
    return name && !(strcmp(name, "C") == 0 || strcmp(name, "POSIX") == 0);
}

static void init_locale_numbers() {
    struct lconv const* locale = localeconv();
    int dp = (unsigned char)locale->decimal_point[0];
    if (!dp || locale->decimal_point[1]) dp = '.';
    g_cfg.decimal_point = dp;
    int ts = (unsigned char)locale->thousands_sep[0];
    if (!ts || locale->thousands_sep[1]) ts = NON_CHAR;
    g_cfg.thousands_sep = ts;
}

// Transparent huge pages for all large malloc()ed memory (pS5's internal
// arrays, key arenas, ...): glibc only reads GLIBC_TUNABLES at start-up, so
// re-execute ourselves once with glibc.malloc.hugetlb=1 added.  This cuts the
// minor page faults (serialised in the kernel on big NUMA machines) ~6x.
static void maybe_reexec_with_thp(char** argv) {
    if (getenv("PARSORT_NO_THP") || getenv("PARSORT_REEXECED")) return;
    const char* old = getenv("GLIBC_TUNABLES");
    if (old && strstr(old, "glibc.malloc.hugetlb")) return;
    std::string t = old && *old ? std::string(old) + ":glibc.malloc.hugetlb=1" : "glibc.malloc.hugetlb=1";
    setenv("GLIBC_TUNABLES", t.c_str(), 1);
    setenv("PARSORT_REEXECED", "1", 1);
    execv("/proc/self/exe", argv);
    // exec failed: just continue without
}

int main(int argc, char** argv) {
    maybe_reexec_with_thp(argv);
    unsetenv("PARSORT_REEXECED");   // children (compressors) do not need it
    // OpenMP worker threads must not spin while pS5's own thread pool runs.
    setenv("OMP_WAIT_POLICY", "passive", 0);
    phase_init();
    PhaseScope ph_init("init (locale, options)");
    set_program_name(argv[0]);
    setlocale(LC_ALL, "");
    g_cfg.hard_LC_COLLATE = hard_locale(LC_COLLATE);
    g_cfg.hard_LC_TIME = hard_locale(LC_TIME);
    init_locale_numbers();
    inittables();

    Options opt = parse_options(argc, argv);   // exits on error
    ph_init.end();

    int P = (int)opt.nthreads;
    if (P <= 0) {
        P = getenv("OMP_NUM_THREADS") ? omp_get_max_threads() : (int)std::thread::hardware_concurrency();
        if (P <= 0) P = 1;
    }
    omp_set_dynamic(0);
    g_tiny_chunks = getenv("PARSORT_TINY_CHUNKS") != nullptr;

    if (opt.checkonly) {
        if (opt.files.size() > 1)
            die("extra operand '%s' not allowed with -%c", opt.files[1].c_str(), opt.checkonly);
        if (opt.outfile)
            die("options '-%co' are incompatible", opt.checkonly);
        return check_file(opt.files[0], opt.checkonly) ? 0 : 1;
    }
    if (opt.mergeonly) merge_files(opt, P);
    else sort_files(opt, P);
    // Exit without destructors/free(): releasing many GB of buffers would be a
    // long serial teardown.  Output was written with write(2); nothing buffered.
    fflush(stdout);
    tmp_cleanup();
    phase_report();
    _exit(0);
}
