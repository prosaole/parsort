// io.hpp - input reading and output writing (M0: in-memory, single threaded).
#pragma once
#include "compare.hpp"
#include <memory>
#include <string>
#include <vector>

namespace parsort {

struct InputData {
    std::vector<std::unique_ptr<CharBuf>> buffers;  // owns line storage
    LineVec lines;
    bool has_nul = false;   // some line contains a NUL byte (not its terminator)
};

// Read all FILES ("-" = stdin) in order.  Every record's delimiter is replaced
// by '\0' (GNU does the same), a missing final delimiter is supplied.
void read_inputs(const std::vector<std::string>& files, InputData& in, int nthreads);

// Write LINES (honouring -u) to OUTFILE or stdout.
void write_output(const LineVec& lines, const char* outfile, int nthreads);

} // namespace parsort
