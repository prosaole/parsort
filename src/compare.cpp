// compare.cpp - port of GNU sort's key extraction and comparison.
//
// Derived from GNU coreutils src/sort.c (begfield, limfield, keycompare,
// compare, numcompare, general_numcompare, human_numcompare, getmonth,
// inittables) and gnulib memcoll.c / filevercmp.c.  GPLv3+.
#include "compare.hpp"
#include "gnulib/strnumcmp.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <langinfo.h>

namespace parsort {

Config g_cfg;
bool g_tiny_chunks = false;

bool blanks[256];
bool nondictionary[256];
bool nonprinting[256];
char fold_toupper[256];

static inline unsigned char to_uchar(char c) { return (unsigned char)c; }

// ---------------------------------------------------------------------------
// Month table
// ---------------------------------------------------------------------------
struct Month { std::string name; int val; };
static Month monthtab[12] = {
    {"APR", 4}, {"AUG", 8}, {"DEC", 12}, {"FEB", 2}, {"JAN", 1}, {"JUL", 7},
    {"JUN", 6}, {"MAR", 3}, {"MAY", 5}, {"NOV", 11}, {"OCT", 10}, {"SEP", 9}};

void inittables() {
    for (int i = 0; i < 256; ++i) {
        blanks[i] = i == '\n' || isblank(i);
        nondictionary[i] = !blanks[i] && !isalnum(i);
        nonprinting[i] = !isprint(i);
        fold_toupper[i] = (char)toupper(i);
    }
    if (g_cfg.hard_LC_TIME) {
        for (int i = 0; i < 12; ++i) {
            const char* s = nl_langinfo(ABMON_1 + i);
            std::string name;
            for (const char* p = s; *p; ++p)
                if (!isblank(to_uchar(*p))) name += fold_toupper[to_uchar(*p)];
            monthtab[i].name = name;
            monthtab[i].val = i + 1;
        }
        std::sort(std::begin(monthtab), std::end(monthtab),
                  [](const Month& a, const Month& b) {
                      return strcmp(a.name.c_str(), b.name.c_str()) < 0;
                  });
    }
}

// ---------------------------------------------------------------------------
// Field location
// ---------------------------------------------------------------------------
const char* begfield(const Line& line, const KeyField& key) {
    const char* ptr = line.text;
    const char* lim = ptr + line.len;
    size_t sword = key.sword;
    size_t schar = key.schar;
    const int tab = g_cfg.tab;

    if (tab != TAB_DEFAULT)
        while (ptr < lim && sword--) {
            const char* sep = (const char*)memchr(ptr, tab, lim - ptr);
            ptr = sep ? sep : lim;
            if (ptr < lim) ++ptr;
        }
    else
        while (ptr < lim && sword--) {
            while (ptr < lim && blanks[to_uchar(*ptr)]) ++ptr;
            while (ptr < lim && !blanks[to_uchar(*ptr)]) ++ptr;
        }

    if (key.skipsblanks)
        while (ptr < lim && blanks[to_uchar(*ptr)]) ++ptr;

    size_t remaining = lim - ptr;
    ptr = schar < remaining ? ptr + schar : lim;
    return ptr;
}

const char* limfield(const Line& line, const KeyField& key) {
    const char* ptr = line.text;
    const char* lim = ptr + line.len;
    size_t eword = key.eword, echar = key.echar;
    const int tab = g_cfg.tab;

    if (echar == 0) eword++;   // skip all of end field

    if (tab != TAB_DEFAULT)
        while (ptr < lim && eword--) {
            const char* sep = (const char*)memchr(ptr, tab, lim - ptr);
            ptr = sep ? sep : lim;
            if (ptr < lim && (eword || echar)) ++ptr;
        }
    else
        while (ptr < lim && eword--) {
            while (ptr < lim && blanks[to_uchar(*ptr)]) ++ptr;
            while (ptr < lim && !blanks[to_uchar(*ptr)]) ++ptr;
        }

    if (echar != 0) {
        if (key.skipeblanks)
            while (ptr < lim && blanks[to_uchar(*ptr)]) ++ptr;
        size_t remaining = lim - ptr;
        ptr = echar < remaining ? ptr + echar : lim;
    }
    return ptr;
}

void init_line_keys(Line& line) {
    if (g_cfg.keys.empty()) { line.keybeg = line.keylim = nullptr; return; }
    const KeyField& key = g_cfg.keys[0];
    line.keylim = (key.eword == SIZE_MAX) ? line.text + line.len : limfield(line, key);
    if (key.sword != SIZE_MAX)
        line.keybeg = begfield(line, key);
    else {
        const char* p = line.text;
        if (key.skipsblanks)
            // GNU relies on the NUL that replaced the delimiter; blanks['\0'] is false.
            while (blanks[to_uchar(*p)]) ++p;
        line.keybeg = p;
    }
}

// ---------------------------------------------------------------------------
// Numeric comparisons
// ---------------------------------------------------------------------------
static int numcompare(const char* a, const char* b) {
    while (blanks[to_uchar(*a)]) a++;
    while (blanks[to_uchar(*b)]) b++;
    return strnumcmp(a, b, g_cfg.decimal_point, g_cfg.thousands_sep);
}

static int nan_compare(long double a, long double b) {
    char buf[2][sizeof "-nan()" + CHAR_BIT * sizeof a];
    snprintf(buf[0], sizeof buf[0], "%Lf", a);
    snprintf(buf[1], sizeof buf[1], "%Lf", b);
    return strcmp(buf[0], buf[1]);
}

static int general_numcompare(const char* sa, const char* sb) {
    char* ea;
    char* eb;
    long double a = strtold(sa, &ea);
    long double b = strtold(sb, &eb);
    if (sa == ea) return sb == eb ? 0 : -1;
    if (sb == eb) return 1;
    return (a < b ? -1
            : a > b ? 1
            : a == b ? 0
            : b == b ? -1
            : a == a ? 1
            : nan_compare(a, b));
}

static char unit_order[256];
static struct UnitInit {
    UnitInit() {
        const char* u = "KMGTPEZYRQ";
        for (int i = 0; u[i]; ++i) unit_order[(unsigned char)u[i]] = (char)(i + 1);
        unit_order[(unsigned char)'k'] = 1;
    }
} unit_init_;

static inline bool c_isdigit(int c) { return '0' <= c && c <= '9'; }

static char traverse_raw_number(const char** number) {
    const char* p = *number;
    char ch;
    char max_digit = '\0';
    bool ends_with_thousands_sep = false;
    while (c_isdigit(ch = *p++)) {
        if (max_digit < ch) max_digit = ch;
        ends_with_thousands_sep = (to_uchar(*p) == g_cfg.thousands_sep);
        if (ends_with_thousands_sep) ++p;
    }
    if (ends_with_thousands_sep) { *number = p - 2; return max_digit; }
    if (to_uchar(ch) == g_cfg.decimal_point)
        while (c_isdigit(ch = *p++))
            if (max_digit < ch) max_digit = ch;
    *number = p - 1;
    return max_digit;
}

static int find_unit_order(const char* number) {
    bool minus_sign = (*number == '-');
    const char* p = number + minus_sign;
    char max_digit = traverse_raw_number(&p);
    if ('0' < max_digit) {
        int order = unit_order[to_uchar(*p)];
        return minus_sign ? -order : order;
    }
    return 0;
}

static int human_numcompare(const char* a, const char* b) {
    while (blanks[to_uchar(*a)]) a++;
    while (blanks[to_uchar(*b)]) b++;
    int diff = find_unit_order(a) - find_unit_order(b);
    return diff ? diff : strnumcmp(a, b, g_cfg.decimal_point, g_cfg.thousands_sep);
}

static int getmonth(const char* month) {
    size_t lo = 0, hi = 12;
    while (blanks[to_uchar(*month)]) month++;
    do {
        size_t ix = (lo + hi) / 2;
        const char* m = month;
        const char* n = monthtab[ix].name.c_str();
        for (;; m++, n++) {
            if (!*n) return monthtab[ix].val;
            if (to_uchar(fold_toupper[to_uchar(*m)]) < to_uchar(*n)) { hi = ix; break; }
            else if (to_uchar(fold_toupper[to_uchar(*m)]) > to_uchar(*n)) { lo = ix + 1; break; }
        }
    } while (lo < hi);
    return 0;
}

// ---------------------------------------------------------------------------
// gnulib memcoll0 (strcoll that copes with embedded NULs).
// s1size/s2size include the terminating NUL.
// ---------------------------------------------------------------------------
static int strcoll_loop(const char* s1, size_t s1size, const char* s2, size_t s2size) {
    int diff;
    while (!(errno = 0, (diff = strcoll(s1, s2)) || errno)) {
        size_t size1 = strlen(s1) + 1;
        size_t size2 = strlen(s2) + 1;
        s1 += size1; s2 += size2;
        s1size -= size1; s2size -= size2;
        if (s1size == 0) return -(s2size != 0);
        if (s2size == 0) return 1;
    }
    return diff;
}

int xmemcoll0(const char* s1, size_t s1size, const char* s2, size_t s2size) {
    if (s1size == s2size && memcmp(s1, s2, s1size) == 0) return 0;
    return strcoll_loop(s1, s1size, s2, s2size);
}

// ---------------------------------------------------------------------------
// gnulib filevercmp (version sort, -V)
// ---------------------------------------------------------------------------
static inline bool c_isalpha(int c) { return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z'); }
static inline bool c_isalnum(int c) { return c_isalpha(c) || c_isdigit(c); }

static ptrdiff_t file_prefixlen(const char* s, ptrdiff_t* len) {
    size_t n = (size_t)*len;   // SIZE_MAX if *len == -1
    ptrdiff_t prefixlen = 0;
    for (ptrdiff_t i = 0;;) {
        if (*len < 0 ? !s[i] : (size_t)i == n) { *len = i; return prefixlen; }
        i++;
        prefixlen = i;
        while ((size_t)i + 1 < n && s[i] == '.' && (c_isalpha(to_uchar(s[i + 1])) || s[i + 1] == '~'))
            for (i += 2; (size_t)i < n && (c_isalnum(to_uchar(s[i])) || s[i] == '~'); i++)
                continue;
    }
}

static int order(const char* s, ptrdiff_t pos, ptrdiff_t len) {
    if (pos == len) return -1;
    unsigned char c = s[pos];
    if (c_isdigit(c)) return 0;
    else if (c_isalpha(c)) return c;
    else if (c == '~') return -2;
    else return c + UCHAR_MAX + 1;
}

static int verrevcmp(const char* s1, ptrdiff_t s1_len, const char* s2, ptrdiff_t s2_len) {
    ptrdiff_t s1_pos = 0, s2_pos = 0;
    while (s1_pos < s1_len || s2_pos < s2_len) {
        int first_diff = 0;
        while ((s1_pos < s1_len && !c_isdigit(to_uchar(s1[s1_pos])))
               || (s2_pos < s2_len && !c_isdigit(to_uchar(s2[s2_pos])))) {
            int s1_c = order(s1, s1_pos, s1_len);
            int s2_c = order(s2, s2_pos, s2_len);
            if (s1_c != s2_c) return s1_c - s2_c;
            s1_pos++; s2_pos++;
        }
        while (s1_pos < s1_len && s1[s1_pos] == '0') s1_pos++;
        while (s2_pos < s2_len && s2[s2_pos] == '0') s2_pos++;
        while (s1_pos < s1_len && s2_pos < s2_len
               && c_isdigit(to_uchar(s1[s1_pos])) && c_isdigit(to_uchar(s2[s2_pos]))) {
            if (!first_diff) first_diff = s1[s1_pos] - s2[s2_pos];
            s1_pos++; s2_pos++;
        }
        if (s1_pos < s1_len && c_isdigit(to_uchar(s1[s1_pos]))) return 1;
        if (s2_pos < s2_len && c_isdigit(to_uchar(s2[s2_pos]))) return -1;
        if (first_diff) return first_diff;
    }
    return 0;
}

int filenvercmp(const char* a, ptrdiff_t alen, const char* b, ptrdiff_t blen) {
    bool aempty = alen < 0 ? !a[0] : !alen;
    bool bempty = blen < 0 ? !b[0] : !blen;
    if (aempty) return -!bempty;
    if (bempty) return 1;
    if (a[0] == '.') {
        if (b[0] != '.') return -1;
        bool adot = alen < 0 ? !a[1] : alen == 1;
        bool bdot = blen < 0 ? !b[1] : blen == 1;
        if (adot) return -!bdot;
        if (bdot) return 1;
        bool adotdot = a[1] == '.' && (alen < 0 ? !a[2] : alen == 2);
        bool bdotdot = b[1] == '.' && (blen < 0 ? !b[2] : blen == 2);
        if (adotdot) return -!bdotdot;
        if (bdotdot) return 1;
    } else if (b[0] == '.')
        return 1;
    ptrdiff_t aprefixlen = file_prefixlen(a, &alen);
    ptrdiff_t bprefixlen = file_prefixlen(b, &blen);
    bool one_pass_only = aprefixlen == alen && bprefixlen == blen;
    int result = verrevcmp(a, aprefixlen, b, bprefixlen);
    return result || one_pass_only ? result : verrevcmp(a, alen, b, blen);
}

// ---------------------------------------------------------------------------
// -R: salted hash (cannot match GNU's random output; only the grouping of
// equal keys and the deterministic tie-break are reproduced).
// ---------------------------------------------------------------------------
static void salted_hash(const char* s, size_t n, uint64_t out[2]) {
    uint64_t h1 = 0xcbf29ce484222325ULL, h2 = 0x84222325cbf29ce4ULL;
    for (int i = 0; i < 16; ++i) {
        h1 = (h1 ^ g_cfg.random_salt[i]) * 0x100000001b3ULL;
        h2 = (h2 ^ g_cfg.random_salt[15 - i]) * 0x100000001b3ULL;
    }
    for (size_t i = 0; i < n; ++i) {
        h1 = (h1 ^ (unsigned char)s[i]) * 0x100000001b3ULL;
        h2 = (h2 + (unsigned char)s[i] + 1) * 0x9E3779B97F4A7C15ULL;
        h2 ^= h2 >> 29;
    }
    h1 ^= h1 >> 33; h1 *= 0xff51afd7ed558ccdULL; h1 ^= h1 >> 33;
    out[0] = h1; out[1] = h2;
}

static int compare_random(const char* ta, size_t lena, const char* tb, size_t lenb) {
    std::string xa, xb;
    const char* ha = ta; size_t hla = lena;
    const char* hb = tb; size_t hlb = lenb;
    if (g_cfg.hard_LC_COLLATE) {
        auto xfrm = [](const char* s, std::string& out) {
            size_t n = strxfrm(nullptr, s, 0);
            out.resize(n + 1);
            strxfrm(&out[0], s, n + 1);
            out.resize(n);
        };
        xfrm(ta, xa); xfrm(tb, xb);
        ha = xa.data(); hla = xa.size(); hb = xb.data(); hlb = xb.size();
    }
    uint64_t da[2], db[2];
    salted_hash(ha, hla, da);
    salted_hash(hb, hlb, db);
    if (da[0] != db[0]) return da[0] < db[0] ? -1 : 1;
    if (da[1] != db[1]) return da[1] < db[1] ? -1 : 1;
    int diff = memcmp(ha, hb, std::min(hla, hlb));
    if (!diff) diff = (hla > hlb) - (hla < hlb);
    return diff;
}

// ---------------------------------------------------------------------------
// keycompare / compare
// ---------------------------------------------------------------------------
bool key_numeric(const KeyField& key) {
    return key.numeric || key.general_numeric || key.human_numeric;
}

bool default_key_compare(const KeyField& key) {
    return !(key.ignore || key.translate || key.skipsblanks || key.skipeblanks
             || key_numeric(key) || key.month || key.version || key.random);
}

static inline int diff_reversed(int diff, bool reversed) {
    return reversed ? (0 > diff) - (0 < diff) : diff;
}

int keycompare(const Line& a, const Line& b) {
    // Per-thread scratch buffer: GNU NUL-terminates the keys in place; we copy
    // so that the shared input buffer stays read-only (thread safety).
    thread_local std::vector<char> scratch;

    size_t ki = 0;
    const KeyField* key = &g_cfg.keys[0];
    const char* texta = a.keybeg;
    const char* textb = b.keybeg;
    const char* lima = a.keylim;
    const char* limb = b.keylim;
    int diff;

    while (true) {
        const char* translate = key->translate;
        const bool* ignore = key->ignore;

        lima = std::max(texta, lima);
        limb = std::max(textb, limb);
        size_t lena = lima - texta;
        size_t lenb = limb - textb;

        if (g_cfg.hard_LC_COLLATE || key_numeric(*key) || key->month || key->random
            || key->version) {
            size_t size = lena + 1 + lenb + 1;
            if (scratch.size() < size) scratch.resize(size);
            char* ta = scratch.data();
            char* tb = ta + lena + 1;
            size_t tlena, tlenb;
            if (ignore || translate) {
                size_t i;
                for (tlena = i = 0; i < lena; i++)
                    if (!(ignore && ignore[to_uchar(texta[i])]))
                        ta[tlena++] = translate ? translate[to_uchar(texta[i])] : texta[i];
                for (tlenb = i = 0; i < lenb; i++)
                    if (!(ignore && ignore[to_uchar(textb[i])]))
                        tb[tlenb++] = translate ? translate[to_uchar(textb[i])] : textb[i];
            } else {
                memcpy(ta, texta, lena); tlena = lena;
                memcpy(tb, textb, lenb); tlenb = lenb;
            }
            ta[tlena] = '\0';
            tb[tlenb] = '\0';

            if (key->numeric) diff = numcompare(ta, tb);
            else if (key->general_numeric) diff = general_numcompare(ta, tb);
            else if (key->human_numeric) diff = human_numcompare(ta, tb);
            else if (key->month) diff = getmonth(ta) - getmonth(tb);
            else if (key->random) diff = compare_random(ta, tlena, tb, tlenb);
            else if (key->version) diff = filenvercmp(ta, tlena, tb, tlenb);
            else {
                if (tlena == 0) diff = -(tlenb != 0);
                else if (tlenb == 0) diff = 1;
                else diff = xmemcoll0(ta, tlena + 1, tb, tlenb + 1);
            }
        } else if (ignore) {
            while (true) {
                while (texta < lima && ignore[to_uchar(*texta)]) ++texta;
                while (textb < limb && ignore[to_uchar(*textb)]) ++textb;
                if (!(texta < lima && textb < limb)) {
                    diff = (texta < lima) - (textb < limb);
                    break;
                }
                if (translate)
                    diff = to_uchar(translate[to_uchar(*texta)]) - to_uchar(translate[to_uchar(*textb)]);
                else
                    diff = to_uchar(*texta) - to_uchar(*textb);
                if (diff) break;
                ++texta; ++textb;
            }
        } else {
            size_t lenmin = std::min(lena, lenb);
            if (lenmin == 0) diff = 0;
            else if (translate) {
                size_t i = 0;
                do {
                    diff = to_uchar(translate[to_uchar(texta[i])]) - to_uchar(translate[to_uchar(textb[i])]);
                    if (diff) break;
                    i++;
                } while (i < lenmin);
            } else
                diff = memcmp(texta, textb, lenmin);
            if (!diff) diff = (lena > lenb) - (lena < lenb);
        }

        if (diff) break;

        if (++ki >= g_cfg.keys.size()) return 0;
        key = &g_cfg.keys[ki];

        if (key->eword != SIZE_MAX)
            lima = limfield(a, *key), limb = limfield(b, *key);
        else
            lima = a.text + a.len, limb = b.text + b.len;

        if (key->sword != SIZE_MAX)
            texta = begfield(a, *key), textb = begfield(b, *key);
        else {
            texta = a.text, textb = b.text;
            if (key->skipsblanks) {
                while (texta < lima && blanks[to_uchar(*texta)]) ++texta;
                while (textb < limb && blanks[to_uchar(*textb)]) ++textb;
            }
        }
    }
    return diff_reversed(diff, key->reverse);
}

int compare(const Line& a, const Line& b) {
    int diff;
    if (!g_cfg.keys.empty()) {
        diff = keycompare(a, b);
        if (diff || g_cfg.unique || g_cfg.stable) return diff;
    }
    size_t alen = a.len, blen = b.len;
    if (alen == 0) diff = -(blen != 0);
    else if (blen == 0) diff = 1;
    else if (g_cfg.hard_LC_COLLATE) diff = xmemcoll0(a.text, alen + 1, b.text, blen + 1);
    else {
        diff = memcmp(a.text, b.text, std::min(alen, blen));
        if (!diff) diff = (alen > blen) - (alen < blen);
    }
    return diff_reversed(diff, g_cfg.reverse);
}

} // namespace parsort
