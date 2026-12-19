// debug.hpp - GNU sort --debug support.
#pragma once
#include "compare.hpp"
#include <string>
namespace parsort {
extern bool g_debug;
// Append LINE as GNU --debug shows it (tabs as '>', key underlines) to OUT.
void debug_line_output(std::string& out, const Line& line);
// GNU's --debug diagnostics on stderr (locale, key warnings).
void debug_warnings(const KeyField& gkey, bool gkey_only);
}
