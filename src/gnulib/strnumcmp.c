/* strnumcmp: copied from GNU coreutils/gnulib (GPLv3+). */
#define _GL_ATTRIBUTE_PURE __attribute__ ((__pure__))
#include "strnumcmp-in.h"
int
strnumcmp (char const *a, char const *b, int decimal_point, int thousands_sep)
{
  return numcompare (a, b, decimal_point, thousands_sep);
}
