// options.hpp - GNU sort option parsing for parsort.
#pragma once
#include <string>
#include <vector>
#include <cstddef>

namespace parsort {

struct Options {
    std::vector<std::string> files;   // "-" = stdin
    const char* outfile = nullptr;
    char checkonly = 0;               // 0, 'c' or 'C'
    bool mergeonly = false;
    size_t nthreads = 0;              // --parallel (0 = default)
    size_t sort_size = 0;             // -S in bytes (0 = default)
    std::vector<std::string> temp_dirs;
    const char* compress_program = nullptr;
    size_t nmerge = 16;
};

Options parse_options(int argc, char** argv);

void set_program_name(const char* argv0);
const char* program_name();
[[noreturn]] void die(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

} // namespace parsort
