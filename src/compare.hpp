// compare.hpp - GNU sort comparison semantics (port of coreutils sort.c).
//
// This file and compare.cpp contain code derived from GNU coreutils
// src/sort.c and gnulib (memcoll, filevercmp), GPLv3+.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include <string>

namespace parsort {

constexpr int TAB_DEFAULT = 256;          // CHAR_MAX+1 style sentinel: "no -t"
constexpr int NON_CHAR = 256;             // no thousands separator

struct KeyField {
    size_t sword = 0;        // zero-origin first field (SIZE_MAX: line start)
    size_t schar = 0;        // zero-origin char offset in first field
    size_t eword = SIZE_MAX; // zero-origin last field (SIZE_MAX: line end)
    size_t echar = 0;        // char offset in last field (0: end of field)
    bool const* ignore = nullptr;
    char const* translate = nullptr;
    bool skipsblanks = false, skipeblanks = false;
    bool numeric = false, general_numeric = false, human_numeric = false;
    bool month = false, random = false, version = false;
    bool reverse = false;
    bool traditional_used = false;
};

// Global comparison configuration (set up once by main, read-only afterwards,
// hence safe to share between threads).
struct Config {
    std::vector<KeyField> keys;     // empty => whole line
    int tab = TAB_DEFAULT;
    bool unique = false;
    bool stable = false;
    bool reverse = false;           // global -r (gkey.reverse)
    bool hard_LC_COLLATE = false;
    bool hard_LC_TIME = false;
    int decimal_point = '.';
    int thousands_sep = NON_CHAR;
    char eolchar = '\n';
    unsigned char random_salt[16] = {0};
};

extern Config g_cfg;

// Test hook: PARSORT_TINY_CHUNKS=1 forces the parallel code paths even for
// tiny inputs (thresholds of 1 line / few bytes).
extern bool g_tiny_chunks;

// character tables (inittables)
extern bool blanks[256];
extern bool nondictionary[256];
extern bool nonprinting[256];
extern char fold_toupper[256];

void inittables();

// A line: text[0..len) is the line without its delimiter; text[len] == '\0'.
struct Line {
    const char* text;
    size_t len;
    const char* keybeg;   // first key start (only if keys non-empty)
    const char* keylim;   // first key limit
};

const char* begfield(const Line& line, const KeyField& key);
const char* limfield(const Line& line, const KeyField& key);
void init_line_keys(Line& line);       // precompute keybeg/keylim

int keycompare(const Line& a, const Line& b);
int compare(const Line& a, const Line& b);

// helpers exposed for tests
int xmemcoll0(const char* s1, size_t s1size, const char* s2, size_t s2size);
int filenvercmp(const char* a, ptrdiff_t alen, const char* b, ptrdiff_t blen);
bool default_key_compare(const KeyField& key);
bool key_numeric(const KeyField& key);
int getmonth(const char* month);
int find_unit_order(const char* number);

} // namespace parsort
