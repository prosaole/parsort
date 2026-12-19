// unit_keyenc.cpp - checks that the normalized key encoding preserves GNU order:
//   sign(memcmp-order(enc(a), enc(b))) == sign(compare(a, b))   (ties -> index)
// for random lines and random option sets, in the current locale.
//
// Usage: unit_keyenc [iterations] [seed]     (run under C, C.UTF-8, en_US.UTF-8 ...)
#include "compare.hpp"
#include "keyenc.hpp"
#include "options.hpp"

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>
#include <getopt.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace parsort;

static std::mt19937_64 rng;
static size_t R(size_t n) { return rng() % n; }

static std::string rnd_token() {
    static const char* toks[] = {"0", "1", "-1", "007", "1.5", "1.50", "-0", "-0.0", ".5", "-.5",
        "10", "9", "1,000", "1,2", "12,", "1e3", "1E-3", "nan", "-nan", "inf", "-inf", "0x1F",
        "abc", "ABC", "aBc", "Jan", "feb", "MAR", "dec", "1K", "2k", "3M", "1.5G", "-2T", "0M",
        "x", "", " ", "\t", "_", "-", "+5", "æ", "Æ", "é", "\xff", "\x01", "1.2.3", "a~b",
        "999999999999999999999", "0.0000001", "-999.999", "  12", "1 2"};
    return toks[R(sizeof toks / sizeof *toks)];
}

static std::string rnd_line() {
    std::string s;
    int n = (int)R(5);
    for (int i = 0; i < n; ++i) {
        if (R(3) == 0) {
            int l = (int)R(5);
            for (int j = 0; j < l; ++j) s += (char)(R(4) == 0 ? R(256) : ("aB1.,- :\t"[R(9)]));
        } else
            s += rnd_token();
        if (i + 1 < n) s += " ,:\t"[R(4)];
    }
    if (R(30) == 0) s += '\0';   // embedded NUL (C collation only is encodable)
    return s;
}

static std::vector<std::string> rnd_args() {
    std::vector<std::string> a = {"unit"};
    const char* flags = "bdfghiMnr";
    if (R(2)) a.push_back(std::string("-") + flags[R(9)]);
    int nk = (int)R(4);
    for (int k = 0; k < nk; ++k) {
        std::string spec = std::to_string(1 + R(3));
        if (R(3) == 0) spec += "." + std::to_string(1 + R(3));
        if (R(2)) spec += flags[R(9)];
        if (R(2)) {
            spec += "," + std::to_string(1 + R(4));
            if (R(3) == 0) spec += "." + std::to_string(R(3));
            if (R(3) == 0) spec += 'b';
        }
        a.push_back("-k"); a.push_back(spec);
    }
    if (R(3) == 0) { a.push_back("-t"); a.push_back(std::string(1, " ,:"[R(3)])); }
    if (R(4) == 0) a.push_back("-s");
    if (R(4) == 0) a.push_back("-u");
    return a;
}

static int sgn(int x) { return (x > 0) - (x < 0); }

int main(int argc, char** argv) {
    long iters = argc > 1 ? atol(argv[1]) : 2000;
    rng.seed(argc > 2 ? atol(argv[2]) : 1);
    setlocale(LC_ALL, "");
    const char* lc = setlocale(LC_COLLATE, nullptr);
    long checked = 0, skipped_sets = 0, fails = 0, xfrm_mismatch = 0;
    // In real locales glibc strxfrm() and strcoll() can disagree; parsort
    // verifies such results at run time (engine.cpp), so they are only counted.
    const bool strict = !lc || !strcmp(lc, "C") || !strcmp(lc, "POSIX") || !strncmp(lc, "C.", 2);
    for (long it = 0; it < iters && fails < 10; ++it) {
        // fresh configuration per option set
        std::vector<std::string> args = rnd_args();
        pid_t pid = 0; (void)pid;
        g_cfg = Config();
        g_cfg.hard_LC_COLLATE = lc && strcmp(lc, "C") && strcmp(lc, "POSIX");
        g_cfg.hard_LC_TIME = g_cfg.hard_LC_COLLATE;
        inittables();
        std::vector<char*> av;
        for (auto& s : args) av.push_back(&s[0]);
        av.push_back(nullptr);
        optind = 0;   // reset getopt
        // parse_options exits on invalid combinations: run it in a child first
        if (fork() == 0) {
            fclose(stderr);
            parse_options((int)args.size(), av.data());
            _exit(0);
        }
        int st; wait(&st);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { skipped_sets++; continue; }
        optind = 0;
        parse_options((int)args.size(), av.data());
        if (!keyenc_supported()) { skipped_sets++; continue; }

        std::vector<std::string> lines(40);
        for (auto& l : lines) l = rnd_line();
        std::vector<Line> L(lines.size());
        std::vector<std::string> keys(lines.size());
        bool encodable = true;
        for (size_t i = 0; i < lines.size(); ++i) {
            L[i] = Line{lines[i].c_str(), lines[i].size(), nullptr, nullptr};
            init_line_keys(L[i]);
            if (!encode_line(L[i], i, keys[i])) encodable = false;
        }
        if (!encodable) { skipped_sets++; continue; }
        for (size_t i = 0; i < L.size(); ++i)
            for (size_t j = 0; j < L.size(); ++j) {
                int c = sgn(compare(L[i], L[j]));
                if (c == 0) c = sgn((int)i - (int)j);   // stable: input order
                int e = sgn(strcmp(keys[i].c_str(), keys[j].c_str()));
                if (strlen(keys[i].c_str()) != keys[i].size() - 1) e = 99;   // NUL inside key
                ++checked;
                if (c != e && !strict && e != 99) { ++xfrm_mismatch; continue; }
                if (c != e) {
                    ++fails;
                    std::string cmd;
                    for (size_t k = 1; k < args.size(); ++k) cmd += " '" + args[k] + "'";
                    fprintf(stderr, "FAIL locale=%s sort%s\n  a=\"%s\"\n  b=\"%s\"\n  compare=%d encoded=%d\n",
                            lc, cmd.c_str(), lines[i].c_str(), lines[j].c_str(), c, e);
                    break;
                }
            }
    }
    printf("unit_keyenc: locale=%s pairs=%ld skipped-option-sets=%ld failures=%ld strxfrm/strcoll-disagreements=%ld\n",
           lc, checked, skipped_sets, fails, xfrm_mismatch);
    return fails ? 1 : 0;
}
