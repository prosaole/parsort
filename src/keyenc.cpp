// keyenc.cpp - normalized key encoding (see keyenc.hpp).
// The semantics mirror compare.cpp (GNU sort keycompare/compare) exactly;
// test/unit_keyenc.cpp checks sign(memcmp(enc(a),enc(b))) == sign(compare(a,b)).
#include "keyenc.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace parsort {

static inline unsigned char to_uchar(char c) { return (unsigned char)c; }

bool keyenc_supported() {
    for (const KeyField& k : g_cfg.keys)
        if (k.random || k.version) return false;
    return true;
}

bool keyenc_whole_line_bytes() {
    return g_cfg.keys.empty() && !g_cfg.hard_LC_COLLATE;
}

void frame(std::string& out, const unsigned char* p, size_t n, bool reverse) {
    if (!reverse) {
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = p[i];
            if (c <= 1) { out += '\x01'; out += (char)(c + 2); }
            else out += (char)c;
        }
        out += '\x01'; out += '\x01';
    } else {
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = (unsigned char)(255 - p[i]);
            if (c <= 1) { out += '\x01'; out += (char)(c + 2); }
            else if (c == 255) { out += '\xff'; out += '\xfe'; }
            else out += (char)c;
        }
        out += '\xff'; out += '\xff';
    }
}

static inline bool c_isdigit(int c) { return '0' <= c && c <= '9'; }

// -n: value semantics of gnulib strnumcmp: optional '-', integer digits
// (leading zeros and thousands separators skipped), optional decimal point +
// fraction digits (trailing zeros irrelevant).  -0 == 0.
bool encode_inner_numeric(const char* s, std::string& out) {
    while (blanks[to_uchar(*s)]) s++;
    const int ts = g_cfg.thousands_sep, dp = g_cfg.decimal_point;
    bool neg = false;
    if (*s == '-') { neg = true; s++; }
    while (*s == '0' || to_uchar(*s) == ts) s++;
    thread_local std::string intd, frac;
    intd.clear(); frac.clear();
    while (c_isdigit(to_uchar(*s))) {
        intd += *s;
        do s++; while (to_uchar(*s) == ts);
    }
    if (to_uchar(*s) == dp) {
        s++;
        while (c_isdigit(to_uchar(*s))) frac += *s++;
        while (!frac.empty() && frac.back() == '0') frac.pop_back();
    }
    if (intd.empty() && frac.empty()) { out += '\x02'; return true; }
    uint64_t len = intd.size();
    unsigned char lb[8];
    for (int i = 0; i < 8; ++i) lb[i] = (unsigned char)(len >> (56 - 8 * i));
    if (!neg) {
        out += '\x03';
        out.append((const char*)lb, 8);
        out += intd;
        out += frac;
    } else {
        out += '\x01';
        for (int i = 0; i < 8; ++i) out += (char)(255 - lb[i]);
        for (char c : intd) out += (char)(255 - (unsigned char)c);
        for (char c : frac) out += (char)(255 - (unsigned char)c);
        out += '\xff';
    }
    return true;
}

// -g: conversion errors < NaNs (ordered by "%Lf" text) < numbers (-0 == 0)
void encode_inner_general(const char* s, std::string& out) {
    char* e;
    long double v = strtold(s, &e);
    if (s == e) { out += '\x00'; return; }
    if (std::isnan(v)) {
        char buf[64];
        snprintf(buf, sizeof buf, "%Lf", v);
        out += '\x01';
        out += buf;
        return;
    }
    out += '\x02';
    if (v == 0) { out += '\x80'; return; }
    if (std::isinf(v)) { out += v > 0 ? '\xf0' : '\x10'; return; }
    bool neg = v < 0;
    int ex;
    long double m = frexpl(neg ? -v : v, &ex);          // m in [0.5, 1)
    uint64_t mant = (uint64_t)ldexpl(m, 64);           // 64 significant bits
    unsigned char b[10];
    uint16_t be = (uint16_t)(ex + 32768);
    b[0] = (unsigned char)(be >> 8); b[1] = (unsigned char)be;
    for (int i = 0; i < 8; ++i) b[2 + i] = (unsigned char)(mant >> (56 - 8 * i));
    out += neg ? '\x40' : '\xc0';
    for (int i = 0; i < 10; ++i) out += (char)(neg ? 255 - b[i] : b[i]);
}

// strxfrm of a NUL-free, NUL-terminated string
static void append_xfrm(const char* s, size_t len, std::string& out) {
    thread_local std::vector<char> buf;
    size_t need = len * 4 + 16;
    if (buf.size() < need) buf.resize(need);
    size_t n = strxfrm(buf.data(), s, buf.size());
    if (n >= buf.size()) {
        buf.resize(n + 1);
        n = strxfrm(buf.data(), s, buf.size());
    }
    out.append(buf.data(), n);
}

bool encode_line(const Line& line, uint64_t index, std::string& out) {
    thread_local std::string inner;
    thread_local std::vector<char> scratch;
    const auto& keys = g_cfg.keys;

    for (size_t ki = 0; ki < keys.size(); ++ki) {
        const KeyField& key = keys[ki];
        const char *texta, *lima;
        if (ki == 0) {
            texta = line.keybeg; lima = line.keylim;
        } else {
            lima = key.eword != SIZE_MAX ? limfield(line, key) : line.text + line.len;
            if (key.sword != SIZE_MAX) texta = begfield(line, key);
            else {
                texta = line.text;
                if (key.skipsblanks)
                    while (texta < lima && blanks[to_uchar(*texta)]) ++texta;
            }
        }
        if (lima < texta) lima = texta;
        size_t lena = lima - texta;
        const char* translate = key.translate;
        const bool* ignore = key.ignore;
        inner.clear();

        if (g_cfg.hard_LC_COLLATE || key_numeric(key) || key.month) {
            if (scratch.size() < lena + 1) scratch.resize(lena + 1);
            char* ta = scratch.data();
            size_t tlena = 0;
            for (size_t i = 0; i < lena; i++)
                if (!(ignore && ignore[to_uchar(texta[i])]))
                    ta[tlena++] = translate ? translate[to_uchar(texta[i])] : texta[i];
            ta[tlena] = '\0';
            if (key.numeric) encode_inner_numeric(ta, inner);
            else if (key.general_numeric) encode_inner_general(ta, inner);
            else if (key.human_numeric) {
                const char* p = ta;
                while (blanks[to_uchar(*p)]) p++;
                inner += (char)(0x40 + find_unit_order(p));
                encode_inner_numeric(p, inner);
            } else if (key.month) inner += (char)getmonth(ta);
            else {   // locale collation of the key (xmemcoll0)
                if (tlena == 0) inner += '\x00';
                else {
                    if (memchr(ta, '\0', tlena)) return false;   // needs strcoll loop
                    inner += '\x01';
                    append_xfrm(ta, tlena, inner);
                }
            }
        } else if (ignore || translate) {
            for (size_t i = 0; i < lena; i++)
                if (!(ignore && ignore[to_uchar(texta[i])]))
                    inner += translate ? translate[to_uchar(texta[i])] : texta[i];
        } else {
            frame(out, (const unsigned char*)texta, lena, key.reverse);
            continue;
        }
        frame(out, (const unsigned char*)inner.data(), inner.size(), key.reverse);
    }

    if (keys.empty() || !(g_cfg.unique || g_cfg.stable)) {
        if (g_cfg.hard_LC_COLLATE) {
            inner.clear();
            if (line.len == 0) inner += '\x00';
            else {
                if (memchr(line.text, '\0', line.len)) return false;
                inner += '\x01';
                append_xfrm(line.text, line.len, inner);
            }
            frame(out, (const unsigned char*)inner.data(), inner.size(), g_cfg.reverse);
        } else
            frame(out, (const unsigned char*)line.text, line.len, g_cfg.reverse);
    }

    for (int i = 9; i >= 0; --i) out += (char)(0x80 | ((index >> (7 * i)) & 0x7f));
    out += '\0';
    return true;
}

} // namespace parsort
