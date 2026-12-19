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

// Split BUF (ending with the delimiter) into LINES (appended).
void split_lines(CharBuf& buf, LineVec& lines, int P, bool& has_nul);

// Sequential output stream (stdout or -o FILE) with -u state across calls.
class Output {
public:
    explicit Output(const char* outfile);
    void emit(const Line* lines, size_t n, int P);   // lines must be sorted
    void close_output();
private:
    void write_all(const char* p, size_t len);
    bool dup_of_saved(const Line& l);
    void save(const Line& l);
    const char* outfile_;
    int fd_ = 1;
    const char* name_ = "standard output";
    bool have_saved_ = false;
    std::string saved_text_;
    Line saved_{};
};

// Write LINES (honouring -u) to OUTFILE or stdout.
void write_output(const LineVec& lines, const char* outfile, int nthreads);

} // namespace parsort
