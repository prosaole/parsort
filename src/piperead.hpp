// piperead.hpp - pipelined input reader (serial read(), parallel everything else).
#pragma once
#include "io.hpp"
#include <cstdint>
namespace parsort {

// Reads the concatenated inputs in chunks of whole lines.  A serial reader
// thread only read()s blocks, finds the last delimiter and hands the block to
// worker threads, which pre-allocate/first-touch buffers and split lines.
class PipeReader {
public:
    explicit PipeReader(const std::vector<std::string>& files);   // opens all (exit 2)
    // Append the next chunk of >= LIMIT bytes (or the rest) to IN; false if no data.
    bool read_chunk(InputData& in, int P, size_t limit);
    bool at_end() const;
private:
    const std::vector<std::string>& files_;
    std::vector<int> fds_;
    size_t fi_ = 0;
    std::vector<char> carry_;
    std::vector<int64_t> pos_;    // regular files: offset of the first unconsumed byte (-1: use read())
    std::vector<int64_t> size_;
};

void read_inputs_pipelined(const std::vector<std::string>& files, InputData& in, int P);
}
