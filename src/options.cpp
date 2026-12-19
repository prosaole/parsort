// options.cpp - option parsing, ported from GNU coreutils src/sort.c main()
// (GPLv3+).
#include "options.hpp"
#include "compare.hpp"
#include "debug.hpp"

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <ctime>
#include <getopt.h>
#include <string>
#include <unistd.h>
#include <sys/resource.h>

namespace parsort {

static std::string g_program_name = "parsort";

void set_program_name(const char* argv0) {
    const char* slash = strrchr(argv0, '/');
    g_program_name = slash ? slash + 1 : argv0;
}
const char* program_name() { return g_program_name.c_str(); }

void die(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s: ", program_name());
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

enum {
    CHECK_OPTION = CHAR_MAX + 1,
    COMPRESS_PROGRAM_OPTION,
    DEBUG_PROGRAM_OPTION,
    FILES0_FROM_OPTION,
    NMERGE_OPTION,
    RANDOM_SOURCE_OPTION,
    SORT_OPTION,
    PARALLEL_OPTION,
    HELP_OPTION,
    VERSION_OPTION
};

static char const short_options[] = "-bcCdfghik:mMno:rRsS:t:T:uVy:z";

static struct option const long_options[] = {
    {"ignore-leading-blanks", no_argument, nullptr, 'b'},
    {"check", optional_argument, nullptr, CHECK_OPTION},
    {"compress-program", required_argument, nullptr, COMPRESS_PROGRAM_OPTION},
    {"debug", no_argument, nullptr, DEBUG_PROGRAM_OPTION},
    {"dictionary-order", no_argument, nullptr, 'd'},
    {"ignore-case", no_argument, nullptr, 'f'},
    {"files0-from", required_argument, nullptr, FILES0_FROM_OPTION},
    {"general-numeric-sort", no_argument, nullptr, 'g'},
    {"ignore-nonprinting", no_argument, nullptr, 'i'},
    {"key", required_argument, nullptr, 'k'},
    {"merge", no_argument, nullptr, 'm'},
    {"month-sort", no_argument, nullptr, 'M'},
    {"numeric-sort", no_argument, nullptr, 'n'},
    {"human-numeric-sort", no_argument, nullptr, 'h'},
    {"version-sort", no_argument, nullptr, 'V'},
    {"random-sort", no_argument, nullptr, 'R'},
    {"random-source", required_argument, nullptr, RANDOM_SOURCE_OPTION},
    {"sort", required_argument, nullptr, SORT_OPTION},
    {"output", required_argument, nullptr, 'o'},
    {"reverse", no_argument, nullptr, 'r'},
    {"stable", no_argument, nullptr, 's'},
    {"batch-size", required_argument, nullptr, NMERGE_OPTION},
    {"buffer-size", required_argument, nullptr, 'S'},
    {"field-separator", required_argument, nullptr, 't'},
    {"temporary-directory", required_argument, nullptr, 'T'},
    {"unique", no_argument, nullptr, 'u'},
    {"zero-terminated", no_argument, nullptr, 'z'},
    {"parallel", required_argument, nullptr, PARALLEL_OPTION},
    {"help", no_argument, nullptr, HELP_OPTION},
    {"version", no_argument, nullptr, VERSION_OPTION},
    {nullptr, 0, nullptr, 0},
};

enum blanktype { bl_start, bl_end, bl_both };

static const char* parse_field_count(const char* string, size_t* val, const char* msgid) {
    if (!isdigit((unsigned char)*string)) {
        if (msgid) die("%s: invalid count at start of '%s'", msgid, string);
        return nullptr;
    }
    errno = 0;
    char* suffix;
    unsigned long long n = strtoull(string, &suffix, 10);
    if (errno == ERANGE || n > SIZE_MAX) n = SIZE_MAX;
    *val = (size_t)n;
    return suffix;
}

static const char* set_ordering(const char* s, KeyField* key, blanktype bt) {
    while (*s) {
        switch (*s) {
        case 'b':
            if (bt == bl_start || bt == bl_both) key->skipsblanks = true;
            if (bt == bl_end || bt == bl_both) key->skipeblanks = true;
            break;
        case 'd': key->ignore = nondictionary; break;
        case 'f': key->translate = fold_toupper; break;
        case 'g': key->general_numeric = true; break;
        case 'h': key->human_numeric = true; break;
        case 'i': if (!key->ignore) key->ignore = nonprinting; break;
        case 'M': key->month = true; break;
        case 'n': key->numeric = true; break;
        case 'R': key->random = true; break;
        case 'r': key->reverse = true; break;
        case 'V': key->version = true; break;
        default: return s;
        }
        ++s;
    }
    return s;
}

[[noreturn]] static void badfieldspec(const char* spec, const char* msgid) {
    die("%s: invalid field specification '%s'", msgid, spec);
}

static std::string key_to_opts(const KeyField& key) {
    std::string o;
    if (key.skipsblanks || key.skipeblanks) o += 'b';
    if (key.ignore == nondictionary) o += 'd';
    if (key.translate) o += 'f';
    if (key.general_numeric) o += 'g';
    if (key.human_numeric) o += 'h';
    if (key.ignore == nonprinting) o += 'i';
    if (key.month) o += 'M';
    if (key.numeric) o += 'n';
    if (key.random) o += 'R';
    if (key.reverse) o += 'r';
    if (key.version) o += 'V';
    return o;
}

static size_t parse_sort_size(const char* s) {
    errno = 0;
    char* end;
    unsigned long long n = strtoull(s, &end, 10);
    if (end == s || errno) die("invalid -S argument '%s'", s);
    unsigned long long mult = 1024;   // default unit: KiB
    if (*end) {
        if (end[1]) die("invalid -S argument '%s'", s);
        switch (*end) {
        case '%': {
            long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
            double total = (double)pages * psz;
            return (size_t)(total * n / 100.0);
        }
        case 'b': mult = 1; break;
        case 'k': case 'K': mult = 1ULL << 10; break;
        case 'M': mult = 1ULL << 20; break;
        case 'G': mult = 1ULL << 30; break;
        case 'T': mult = 1ULL << 40; break;
        case 'P': mult = 1ULL << 50; break;
        case 'E': mult = 1ULL << 60; break;
        default: die("invalid -S argument '%s'", s);
        }
    }
    return (size_t)(n * mult);
}

static void read_random_source(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) die("%s: %s", path, strerror(errno));
    size_t got = fread(g_cfg.random_salt, 1, sizeof g_cfg.random_salt, f);
    fclose(f);
    if (got < sizeof g_cfg.random_salt) die("%s: end of file", path);
}

static void read_urandom_salt() {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t r = read(fd, g_cfg.random_salt, sizeof g_cfg.random_salt);
        (void)r;
        close(fd);
    } else {
        unsigned long long t = (unsigned long long)getpid() ^ (unsigned long long)time(nullptr);
        memcpy(g_cfg.random_salt, &t, sizeof t);
    }
}

static void usage_hint() {
    fprintf(stderr, "Try '%s --help' for more information.\n", program_name());
    exit(2);
}

[[noreturn]] static void print_help() {
    printf("Usage: %s [OPTION]... [FILE]...\n"
           "Parallel, GNU sort compatible sort.  See 'man sort' for option semantics.\n"
           "Supported: -b -d -f -g -h -i -M -n -R -r -V -k -t -s -u -z -c -C -o -m\n"
           "           -S -T --parallel --batch-size --compress-program --files0-from\n"
           "           --random-source --sort=WORD --check[=quiet|silent|diagnose-first]\n",
           program_name());
    exit(0);
}

Options parse_options(int argc, char** argv) {
    Options opt;
    KeyField gkey;
    gkey.sword = SIZE_MAX;
    std::vector<KeyField>& keys = g_cfg.keys;
    const char* files_from = nullptr;
    const char* random_source = nullptr;
    bool posixly_correct = getenv("POSIXLY_CORRECT") != nullptr;
    int posix_ver = 200809;
    if (const char* pv = getenv("_POSIX2_VERSION")) posix_ver = atoi(pv);
    bool traditional_usage = !(200112 <= posix_ver && posix_ver < 200809);
    int c = 0;

    while (true) {
        int oi = -1;
        if (c == -1
            || (posixly_correct && !opt.files.empty()
                && !(traditional_usage && !opt.checkonly && optind != argc
                     && argv[optind][0] == '-' && argv[optind][1] == 'o'
                     && (argv[optind][2] || optind + 1 != argc)))
            || ((c = getopt_long(argc, argv, short_options, long_options, &oi)) == -1)) {
            if (argc <= optind) break;
            opt.files.push_back(argv[optind++]);
            continue;
        }
        switch (c) {
        case 1: {
            bool used_as_key = false;
            if (optarg[0] == '+') {
                bool minus_pos_usage = (optind != argc && argv[optind][0] == '-'
                                        && isdigit((unsigned char)argv[optind][1]));
                traditional_usage |= minus_pos_usage && !posixly_correct;
                if (traditional_usage) {
                    KeyField key;
                    const char* s = parse_field_count(optarg + 1, &key.sword, nullptr);
                    if (s && *s == '.') s = parse_field_count(s + 1, &key.schar, nullptr);
                    if (!(key.sword || key.schar)) key.sword = SIZE_MAX;
                    if (s && !*set_ordering(s, &key, bl_start)) {
                        if (minus_pos_usage) {
                            const char* optarg1 = argv[optind++];
                            s = parse_field_count(optarg1 + 1, &key.eword, "invalid number after '-'");
                            if (*s == '.')
                                s = parse_field_count(s + 1, &key.echar, "invalid number after '.'");
                            if (!key.echar && key.eword) key.eword--;
                            if (*set_ordering(s, &key, bl_end))
                                badfieldspec(optarg1, "stray character in field spec");
                        }
                        key.traditional_used = true;
                        keys.push_back(key);
                        used_as_key = true;
                    }
                }
            }
            if (!used_as_key) opt.files.push_back(optarg);
            break;
        }
        case SORT_OPTION: {
            static const char* const words[] = {"general-numeric", "human-numeric", "month",
                                                "numeric", "random", "version"};
            static const char letters[] = "ghMnRV";
            int found = -1;
            for (int i = 0; i < 6; ++i)
                if (strcmp(optarg, words[i]) == 0) found = i;
            if (found < 0) die("invalid argument '%s' for '--sort'", optarg);
            c = letters[found];
        }
            [[fallthrough]];
        case 'b': case 'd': case 'f': case 'g': case 'h': case 'i':
        case 'M': case 'n': case 'r': case 'R': case 'V': {
            char str[2] = {(char)c, 0};
            set_ordering(str, &gkey, bl_both);
            break;
        }
        case CHECK_OPTION:
            if (optarg) {
                if (!strcmp(optarg, "quiet") || !strcmp(optarg, "silent")) c = 'C';
                else if (!strcmp(optarg, "diagnose-first")) c = 'c';
                else die("invalid argument '%s' for '--check'", optarg);
            } else
                c = 'c';
            [[fallthrough]];
        case 'c':
        case 'C':
            if (opt.checkonly && opt.checkonly != c) die("options '-cC' are incompatible");
            opt.checkonly = (char)c;
            break;
        case COMPRESS_PROGRAM_OPTION:
            if (opt.compress_program && strcmp(opt.compress_program, optarg))
                die("multiple compress programs specified");
            opt.compress_program = optarg;
            break;
        case DEBUG_PROGRAM_OPTION:
            g_debug = true;
            break;
        case FILES0_FROM_OPTION:
            files_from = optarg;
            break;
        case 'k': {
            KeyField key;
            const char* s = parse_field_count(optarg, &key.sword, "invalid number at field start");
            if (!key.sword--) badfieldspec(optarg, "field number is zero");
            if (*s == '.') {
                s = parse_field_count(s + 1, &key.schar, "invalid number after '.'");
                if (!key.schar--) badfieldspec(optarg, "character offset is zero");
            }
            if (!(key.sword || key.schar)) key.sword = SIZE_MAX;
            s = set_ordering(s, &key, bl_start);
            if (*s != ',') {
                key.eword = SIZE_MAX;
                key.echar = 0;
            } else {
                s = parse_field_count(s + 1, &key.eword, "invalid number after ','");
                if (!key.eword--) badfieldspec(optarg, "field number is zero");
                if (*s == '.') s = parse_field_count(s + 1, &key.echar, "invalid number after '.'");
                s = set_ordering(s, &key, bl_end);
            }
            if (*s) badfieldspec(optarg, "stray character in field spec");
            keys.push_back(key);
            break;
        }
        case 'm':
            opt.mergeonly = true;
            break;
        case NMERGE_OPTION: {
            char* end;
            unsigned long long n = strtoull(optarg, &end, 10);
            if (*end || n < 2) die("invalid --batch-size argument '%s'", optarg);
            opt.nmerge = (size_t)n;
            break;
        }
        case 'o':
            if (opt.outfile && strcmp(opt.outfile, optarg)) die("multiple output files specified");
            opt.outfile = optarg;
            break;
        case RANDOM_SOURCE_OPTION:
            if (random_source && strcmp(random_source, optarg)) die("multiple random sources specified");
            random_source = optarg;
            break;
        case 's':
            g_cfg.stable = true;
            break;
        case 'S':
            opt.sort_size = parse_sort_size(optarg);
            break;
        case 't': {
            int newtab = (unsigned char)optarg[0];
            if (!newtab) die("empty tab");
            if (optarg[1]) {
                if (!strcmp(optarg, "\\0")) newtab = '\0';
                else die("multi-character tab '%s'", optarg);
            }
            if (g_cfg.tab != TAB_DEFAULT && g_cfg.tab != newtab) die("incompatible tabs");
            g_cfg.tab = newtab;
            break;
        }
        case 'T':
            opt.temp_dirs.push_back(optarg);
            break;
        case PARALLEL_OPTION: {
            char* end;
            unsigned long long n = strtoull(optarg, &end, 10);
            if (*end || n == 0) die("invalid number of threads: '%s'", optarg);
            opt.nthreads = (size_t)n;
            break;
        }
        case 'u':
            g_cfg.unique = true;
            break;
        case 'y':
            if (optarg == argv[optind - 1]) {
                const char* p;
                for (p = optarg; isdigit((unsigned char)*p); p++) continue;
                optind -= (*p != '\0');
            }
            break;
        case 'z':
            g_cfg.eolchar = 0;
            break;
        case HELP_OPTION:
            print_help();
            break;
        case VERSION_OPTION:
            printf("parsort (GNU sort compatible) 0.1 (git %s)\n", PARSORT_GIT);
            exit(0);
        default:
            usage_hint();
        }
    }

    if (files_from) {
        if (!opt.files.empty()) {
            fprintf(stderr, "%s: extra operand '%s'\n", program_name(), opt.files[0].c_str());
            fprintf(stderr, "file operands cannot be combined with --files0-from\n");
            usage_hint();
        }
        FILE* f = strcmp(files_from, "-") == 0 ? stdin : fopen(files_from, "r");
        if (!f) die("cannot open '%s' for reading: %s", files_from, strerror(errno));
        std::string cur;
        int ch;
        size_t idx = 0;
        bool any = false;
        while ((ch = getc(f)) != EOF) {
            any = true;
            if (ch == '\0') {
                ++idx;
                if (cur.empty()) die("%s:%zu: invalid zero-length file name", files_from, idx);
                if (f == stdin && cur == "-")
                    die("when reading file names from standard input, no file name of '-' allowed");
                opt.files.push_back(cur);
                cur.clear();
            } else
                cur += (char)ch;
        }
        if (!cur.empty()) opt.files.push_back(cur);
        if (f != stdin) fclose(f);
        if (!any || opt.files.empty()) die("no input from '%s'", files_from);
    }

    // Inheritance of global options to individual keys.
    bool need_random = false;
    for (KeyField& key : keys) {
        if (default_key_compare(key) && !key.reverse) {
            key.ignore = gkey.ignore;
            key.translate = gkey.translate;
            key.skipsblanks = gkey.skipsblanks;
            key.skipeblanks = gkey.skipeblanks;
            key.month = gkey.month;
            key.numeric = gkey.numeric;
            key.general_numeric = gkey.general_numeric;
            key.human_numeric = gkey.human_numeric;
            key.version = gkey.version;
            key.random = gkey.random;
            key.reverse = gkey.reverse;
        }
        need_random |= key.random;
    }
    bool gkey_only = false;
    if (keys.empty() && !default_key_compare(gkey)) {
        gkey_only = true;
        keys.push_back(gkey);
        need_random |= gkey.random;
    }

    // check_ordering_compatibility
    for (KeyField& key : keys) {
        if (1 < (key.numeric + key.general_numeric + key.human_numeric + key.month
                 + (key.version | key.random | !!key.ignore))) {
            KeyField k = key;
            k.skipsblanks = k.skipeblanks = k.reverse = false;
            die("options '-%s' are incompatible", key_to_opts(k).c_str());
        }
    }

    if (g_debug) {
        if (opt.checkonly || opt.outfile)
            die("options '-%c --debug' are incompatible", opt.checkonly ? opt.checkonly : 'o');
        debug_warnings(gkey, gkey_only);
    }
    g_cfg.reverse = gkey.reverse;
    if (need_random) {
        if (random_source) read_random_source(random_source);
        else read_urandom_salt();
    }

    if (opt.temp_dirs.empty()) {
        const char* t = getenv("TMPDIR");
        opt.temp_dirs.push_back(t ? t : "/tmp");
    }
    if (opt.files.empty()) opt.files.push_back("-");
    return opt;
}

} // namespace parsort
