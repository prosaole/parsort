// main.cpp - parsort: GNU sort compatible command line front end.
//
// Option handling follows GNU coreutils src/sort.c (GPLv3+).
// M0: single-threaded reference path (std::stable_sort with the ported GNU
// compare()).  Later milestones replace the sort/IO engine, not the semantics.
#include "compare.hpp"
#include "options.hpp"
#include "io.hpp"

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

// -c / -C: returns true if ordered.
static bool check_sorted(const std::vector<Line>& lines, const char* file_name, char checkonly) {
    int nonunique = !g_cfg.unique;
    for (size_t i = 1; i < lines.size(); ++i) {
        if (nonunique <= compare(lines[i - 1], lines[i])) {
            if (checkonly == 'c') {
                fprintf(stderr, "%s: %s:%zu: disorder: ", program_name(), file_name, i + 1);
                fwrite(lines[i].text, 1, lines[i].len, stderr);
                fputc(g_cfg.eolchar, stderr);
            }
            return false;
        }
    }
    return true;
}

int main(int argc, char** argv) {
    set_program_name(argv[0]);
    setlocale(LC_ALL, "");
    g_cfg.hard_LC_COLLATE = hard_locale(LC_COLLATE);
    g_cfg.hard_LC_TIME = hard_locale(LC_TIME);
    init_locale_numbers();
    inittables();

    Options opt = parse_options(argc, argv);   // exits on error

    if (opt.checkonly) {
        if (opt.files.size() > 1)
            die("extra operand '%s' not allowed with -%c", opt.files[1].c_str(), opt.checkonly);
        if (opt.outfile)
            die("options '-%co' are incompatible", opt.checkonly);
        InputData in;
        read_inputs(opt.files, in);
        bool ok = check_sorted(in.lines, opt.files[0].c_str(), opt.checkonly);
        return ok ? 0 : 1;
    }

    InputData in;
    read_inputs(opt.files, in);   // checks all inputs readable (exit 2 otherwise)

    std::stable_sort(in.lines.begin(), in.lines.end(),
                     [](const Line& a, const Line& b) { return compare(a, b) < 0; });

    write_output(in.lines, opt.outfile);
    return 0;
}
