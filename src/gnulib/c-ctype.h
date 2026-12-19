/* Minimal shim of gnulib c-ctype.h for strnumcmp-in.h (C locale digit test). */
#ifndef PARSORT_C_CTYPE_SHIM
#define PARSORT_C_CTYPE_SHIM
#include <stdbool.h>
static inline bool c_isdigit (int c) { return '0' <= c && c <= '9'; }
#endif
