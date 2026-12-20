// debug.cpp - --debug output, ported from GNU coreutils src/sort.c
// (debug_width, mark_key, debug_key, debug_line, key_warnings).  GPLv3+.
#include "debug.hpp"
#include "options.hpp"

#include <cctype>
#include <climits>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>
#include <langinfo.h>

namespace parsort {

bool g_debug = false;

static inline unsigned char to_uchar(char c) { return (unsigned char)c; }

// gnulib mbsnwidth(buf, n, 0)
static size_t mbsnwidth0(const char* p, size_t n) {
    const char* plimit = p + n;
    size_t width = 0;
    if (MB_CUR_MAX > 1) {
        mbstate_t st;
        memset(&st, 0, sizeof st);
        while (p < plimit) {
            unsigned char c = (unsigned char)*p;
            if (c < 0x80 && (isprint(c) || c == ' ')) {   // fast path for ASCII
                if (isprint(c)) width++;
                else if (!iscntrl(c)) width++;
                p++;
                continue;
            }
            wchar_t wc;
            size_t bytes = mbrtowc(&wc, p, plimit - p, &st);
            if (bytes == (size_t)-1) { p++; width++; memset(&st, 0, sizeof st); continue; }
            if (bytes == (size_t)-2) { width++; break; }   // incomplete at end
            if (bytes == 0) bytes = 1;
            int w = wcwidth(wc);
            if (w >= 0) width += (size_t)w;
            else if (!iswcntrl(wc)) width++;
            p += bytes;
        }
        return width;
    }
    while (p < plimit) {
        unsigned char c = (unsigned char)*p++;
        if (isprint(c)) width++;
        else if (!iscntrl(c)) width++;
    }
    return width;
}

static size_t debug_width(const char* text, const char* lim) {
    size_t width = mbsnwidth0(text, lim - text);
    while (text < lim) width += (*text++ == '\t');
    return width;
}

static void mark_key(std::string& out, size_t offset, size_t width) {
    out.append(offset, ' ');
    if (!width) out += "^ no match for key\n";
    else { out.append(width, '_'); out += '\n'; }
}

static void debug_key(std::string& out, const Line& line, const KeyField* key) {
    const char* text = line.text;
    const char* beg = text;
    const char* lim = text + line.len;
    if (key) {
        if (key->sword != SIZE_MAX) beg = begfield(line, *key);
        if (key->eword != SIZE_MAX) {
            lim = limfield(line, *key);
            if (lim < beg) lim = beg;
        }
        if ((key->skipsblanks && key->sword == SIZE_MAX) || key->month || key_numeric(*key)) {
            // GNU NUL-terminates at lim temporarily; work on a copy
            std::string tmp(beg < lim ? std::string(beg, lim) : std::string());
            const char* b0 = tmp.c_str();
            const char* b = b0;
            while (blanks[to_uchar(*b)]) b++;
            size_t blank_skip = b - b0;
            const char* nbeg = beg + blank_skip;
            const char* tighter;
            if (lim < nbeg) tighter = lim;
            else if (key->month) {
                char* ea = (char*)b;
                getmonth(b, &ea);
                tighter = nbeg + (ea - b);
            } else if (key->general_numeric) {
                char* ea;
                strtold(b, &ea);
                tighter = nbeg + (ea - b);
            } else if (key->numeric || key->human_numeric) {
                tighter = nbeg;
                const char* p = b + (*b == '-');
                char max_digit = traverse_raw_number(&p);
                if ('0' <= max_digit) {
                    unsigned char ch = *p;
                    tighter = nbeg + (p - b) + (key->human_numeric && unit_order[ch]);
                }
            } else
                tighter = lim;
            beg = nbeg;
            lim = tighter;
        }
    }
    size_t offset = debug_width(text, beg);
    size_t width = lim > beg ? debug_width(beg, lim) : 0;
    mark_key(out, offset, width);
}

void debug_line_output(std::string& out, const Line& line) {
    for (size_t i = 0; i < line.len; ++i) out += line.text[i] == '\t' ? '>' : line.text[i];
    out += '\n';
    const auto& keys = g_cfg.keys;
    if (keys.empty()) { debug_key(out, line, nullptr); return; }
    // do debug_key(key) while (key && ((key = key->next) || !(unique || stable)));
    size_t i = 0;
    const KeyField* key = &keys[0];
    while (true) {
        debug_key(out, line, key);
        if (!key) break;
        ++i;
        if (i < keys.size()) key = &keys[i];
        else if (!(g_cfg.unique || g_cfg.stable)) key = nullptr;
        else break;
    }
}

// gnulib quote(): curly quotes in UTF-8 locales
static std::string q(const std::string& x) {
    const char* cs = nl_langinfo(CODESET);
    bool utf8 = cs && (!strcmp(cs, "UTF-8") || !strcmp(cs, "utf8"));
    return utf8 ? "\u2018" + x + "\u2019" : "'" + x + "'";
}
static void warn(const std::string& msg) { fprintf(stderr, "%s: %s\n", program_name(), msg.c_str()); }

void debug_warnings(const KeyField& gkey, bool gkey_only) {
    const char* lc = setlocale(LC_COLLATE, nullptr);
    if (g_cfg.hard_LC_COLLATE || g_cfg.collate_is_bytes)
        warn("text ordering performed using " + q(lc ? lc : "") + " sorting rules");
    else
        warn("text ordering performed using simple byte comparison");

    KeyField ugkey = gkey;
    unsigned long keynum = 1;
    bool basic_numeric_field = false, general_numeric_field = false;
    bool basic_numeric_field_span = false, general_numeric_field_span = false;
    const int tab = g_cfg.tab;
    for (const KeyField& k : g_cfg.keys) {
        const KeyField* key = &k;
        if (key_numeric(*key)) {
            if (key->general_numeric) general_numeric_field = true;
            else basic_numeric_field = true;
        }
        if (key->traditional_used) {
            size_t sword = key->sword, eword = key->eword;
            if (sword == SIZE_MAX) sword++;
            std::string o = "+" + std::to_string(sword), n = "-k " + std::to_string(sword + 1);
            if (key->eword != SIZE_MAX) {
                o += " -" + std::to_string(eword + 1);
                n += "," + std::to_string(eword + 1 + (key->echar == SIZE_MAX));
            }
            warn("obsolescent key '" + o + "' used; consider '" + n + "' instead");
        }
        bool zero_width = key->sword != SIZE_MAX && key->eword < key->sword;
        if (zero_width) warn("key " + std::to_string(keynum) + " has zero width and will be ignored");
        bool implicit_skip = key_numeric(*key) || key->month;
        bool line_offset = key->eword == 0 && key->echar != 0;
        if (!zero_width && !gkey_only && tab == TAB_DEFAULT && !line_offset
            && ((!key->skipsblanks && !implicit_skip) || (!key->skipsblanks && key->schar)
                || (!key->skipeblanks && key->echar)))
            warn("leading blanks are significant in key " + std::to_string(keynum)
                 + "; consider also specifying 'b'");
        if (!gkey_only && key_numeric(*key)) {
            size_t sword = key->sword + 1, eword = key->eword + 1;
            if (!sword) sword++;
            if (!eword || sword < eword) {
                warn("key " + std::to_string(keynum) + " is numeric and spans multiple fields");
                if (key->general_numeric) general_numeric_field_span = true;
                else basic_numeric_field_span = true;
            }
        }
        if (ugkey.ignore && ugkey.ignore == key->ignore) ugkey.ignore = nullptr;
        if (ugkey.translate && ugkey.translate == key->translate) ugkey.translate = nullptr;
        ugkey.skipsblanks &= !key->skipsblanks;
        ugkey.skipeblanks &= !key->skipeblanks;
        ugkey.month &= !key->month;
        ugkey.numeric &= !key->numeric;
        ugkey.general_numeric &= !key->general_numeric;
        ugkey.human_numeric &= !key->human_numeric;
        ugkey.random &= !key->random;
        ugkey.version &= !key->version;
        ugkey.reverse &= !key->reverse;
        keynum++;
    }
    bool number_locale_warned = false;
    const int ts = g_cfg.thousands_sep, dp = g_cfg.decimal_point;
    if (basic_numeric_field_span) {
        if (tab == TAB_DEFAULT ? ts != NON_CHAR && isblank(ts) : tab == ts) {
            warn("field separator " + q(std::string(1, (char)ts)) + " is treated as a group separator in numbers");
            number_locale_warned = true;
        }
    }
    if (basic_numeric_field_span || general_numeric_field_span) {
        if (tab == TAB_DEFAULT ? ts != NON_CHAR && isblank(dp) : tab == dp) {
            warn("field separator " + q(std::string(1, (char)dp)) + " is treated as a decimal point in numbers");
            number_locale_warned = true;
        } else if (tab == '-')
            warn("field separator '-' is treated as a minus sign in numbers");
        else if (general_numeric_field_span && tab == '+')
            warn("field separator '+' is treated as a plus sign in numbers");
    }
    if ((basic_numeric_field || general_numeric_field) && !number_locale_warned)
        warn("note numbers use " + q(std::string(1, (char)dp)) + " as a decimal point in this locale");
    bool stable_or_unique = g_cfg.stable || g_cfg.unique;
    if (!default_key_compare(ugkey) || (ugkey.reverse && stable_or_unique && !g_cfg.keys.empty())) {
        bool rev = ugkey.reverse;
        if (!stable_or_unique) ugkey.reverse = false;
        std::string o;
        if (ugkey.skipsblanks || ugkey.skipeblanks) o += 'b';
        if (ugkey.ignore == nondictionary) o += 'd';
        if (ugkey.translate) o += 'f';
        if (ugkey.general_numeric) o += 'g';
        if (ugkey.human_numeric) o += 'h';
        if (ugkey.ignore == nonprinting) o += 'i';
        if (ugkey.month) o += 'M';
        if (ugkey.numeric) o += 'n';
        if (ugkey.random) o += 'R';
        if (ugkey.reverse) o += 'r';
        if (ugkey.version) o += 'V';
        warn(std::string(o.size() == 1 ? "option '-" : "options '-") + o + (o.size() == 1 ? "' is ignored" : "' are ignored"));
        ugkey.reverse = rev;
    }
    if (ugkey.reverse && !stable_or_unique && !g_cfg.keys.empty())
        warn("option '-r' only applies to last-resort comparison");
}

} // namespace parsort
