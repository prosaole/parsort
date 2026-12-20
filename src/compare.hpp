// compare.hpp - GNU sort comparison semantics (port of coreutils sort.c).
//
// This file and compare.cpp contain code derived from GNU coreutils
// src/sort.c and gnulib (memcoll, filevercmp), GPLv3+.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include <string>
#include <memory>
#include <type_traits>
#include <utility>
#include <cstdlib>
#include <new>
#include <sys/mman.h>

namespace parsort {

// Allocator that default-initializes (i.e. does NOT zero) trivial elements.
// std::vector<T>(n)/resize() would otherwise memset the whole array on one
// thread - a serial step and serial page faults before any parallel work.
template <typename T, typename A = std::allocator<T>>
struct default_init_alloc : A {
    template <typename U> struct rebind {
        using other = default_init_alloc<U, typename std::allocator_traits<A>::template rebind_alloc<U>>;
    };
    using A::A;
    using value_type = typename std::allocator_traits<A>::value_type;
    // Large arrays: 2 MiB aligned + MADV_HUGEPAGE -> far fewer page faults.
    value_type* allocate(size_t n) {
        size_t bytes = n * sizeof(value_type);
        if (bytes < (size_t(8) << 20)) return A::allocate(n);
        const size_t HP = size_t(2) << 20;
        size_t rounded = (bytes + HP - 1) / HP * HP;
        void* p = aligned_alloc(HP, rounded);
        if (!p) throw std::bad_alloc();
        madvise(p, rounded, MADV_HUGEPAGE);
        return static_cast<value_type*>(p);
    }
    void deallocate(value_type* p, size_t n) {
        if (n * sizeof(value_type) < (size_t(8) << 20)) A::deallocate(p, n);
        else free(p);
    }
    template <typename U>
    void construct(U* p) noexcept(std::is_nothrow_default_constructible<U>::value) { ::new ((void*)p) U; }
    template <typename U, typename... Args>
    void construct(U* p, Args&&... args) {
        std::allocator_traits<A>::construct(static_cast<A&>(*this), p, std::forward<Args>(args)...);
    }
};
template <typename T> using fvec = std::vector<T, default_init_alloc<T>>;


constexpr int TAB_DEFAULT = 256;          // CHAR_MAX+1 style sentinel: "no -t"
constexpr int NON_CHAR = 128;             // no thousands separator: CHAR_MAX + 1 like GNU (so byte 0x80 acts as one, exactly as in GNU sort)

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
    bool collate_is_bytes = false;   // locale whose strcoll == byte order (C.UTF-8): hard_LC_COLLATE cleared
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
using LineVec = fvec<Line>;
using CharBuf = fvec<char>;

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
int getmonth(const char* month, char** ea = nullptr);
char traverse_raw_number(const char** number);
extern char unit_order[256];
int find_unit_order(const char* number);

} // namespace parsort
