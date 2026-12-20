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

// Does strcoll() order exactly like strcmp() (byte order) in this locale?
// glibc's C.UTF-8 collates by code point, which equals byte order for valid
// UTF-8.  Probe it with ASCII, every single byte, invalid UTF-8 (lone
// continuation bytes, overlong forms, surrogates, > U+10FFFF), and valid
// sequences of all lengths, as single strings and as prefixes/suffixes.
// Only if every pair agrees in sign is the byte-order fast path used.
static bool strcoll_is_bytes() {
    const char* e = getenv("PARSORT_COLLATE_BYTES");
    if (e && !strcmp(e, "0")) return false;
    std::vector<std::string> atoms;
    for (int c = 1; c < 256; ++c) atoms.push_back(std::string(1, (char)c));
    const char* seqs[] = {"\xc2\x80", "\xc3\xa6", "\xc3\x86", "\xc3\xa5", "\xdf\xbf", "\xe0\xa0\x80",
                          "\xe2\x82\xac", "\xef\xbf\xbd", "\xef\xbf\xbf", "\xf0\x90\x80\x80",
                          "\xf0\x9f\x98\x80", "\xf4\x8f\xbf\xbf", "\xf4\x90\x80\x80", "\xed\xa0\x80",
                          "\xed\xbf\xbf", "\xc0\x80", "\xc1\xbf", "\xe0\x80\x80", "\xf8\x88\x80\x80\x80",
                          "\xc3", "\xe2\x82", "\xf0\x9f\x98", "\x80\x80", "\xfe\xff", "a\xcc\x81",
                          "\xc3\xa1", "A", "a", "B", "b", "Z", "z", " a", "a ", "-", "a-b", "ab", "a b", "1", "10", "9"};
    for (const char* s : seqs) atoms.push_back(s);
    std::vector<std::string> probes = atoms;
    const char* mix[] = {"a", "A", "\xc3\xa6", "\x80", "\xc3", "\xf0\x9f\x98\x80", " ", "z"};
    for (const char* x : mix)
        for (const auto& y : atoms) { probes.push_back(x + y); probes.push_back(y + x); }
    auto agree = [](const std::string& a, const std::string& b) {
        int c = strcoll(a.c_str(), b.c_str()), m = strcmp(a.c_str(), b.c_str());
        return (c > 0) == (m > 0) && (c < 0) == (m < 0);
    };
    // adjacent pairs in byte order (strcoll is a total order) + every probe vs every atom
    std::vector<std::string> sorted = probes;
    std::sort(sorted.begin(), sorted.end());
    for (size_t i = 1; i < sorted.size(); ++i)
        if (!agree(sorted[i - 1], sorted[i])) return false;
    for (const auto& a : probes)
        for (const auto& b : atoms) {
            int c = strcoll(a.c_str(), b.c_str()), m = strcmp(a.c_str(), b.c_str());
            if ((c > 0) != (m > 0) || (c < 0) != (m < 0)) return false;
        }
    return true;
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
    if (g_cfg.hard_LC_COLLATE && strcoll_is_bytes()) {
        g_cfg.hard_LC_COLLATE = false;   // byte order == locale order: zero-copy / memcmp keys
        g_cfg.collate_is_bytes = true;
    }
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
