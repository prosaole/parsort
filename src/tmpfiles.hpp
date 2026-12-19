// tmpfiles.hpp - temporary storage for the external sort.
//
// A TmpStore is ONE temporary file that is unlinked immediately after it is
// created: mkstemp() in a -T directory (round robin; default $TMPDIR, /tmp),
// open a second, read-only descriptor on it, unlink() it - all with signals
// blocked, so the name exists only for microseconds and nothing is ever left
// behind (not even after SIGKILL).  Afterwards the file lives only through its
// two descriptors:
//   * pieces are appended sequentially through the write descriptor
//     (optionally each piece through its own --compress-program process);
//   * after writing has finished, the pieces are read back sequentially, in
//     order, through the read descriptor (which is still at offset 0; no seeks),
//     compressed pieces through their own "PROG -d" process fed with exactly
//     the piece's compressed bytes.
#pragma once
#include "compare.hpp"
#include <memory>
#include <string>
#include <vector>

namespace parsort {

void tmp_init(const std::vector<std::string>& dirs, const char* compress_program);
void tmp_cleanup();                     // kill compressor children (files are already unlinked)
bool tmp_compressing();

struct Piece {
    size_t bytes = 0;                   // uncompressed payload
    size_t stored = 0;                  // bytes in the file (compressed size)
    size_t lines = 0;
    bool compressed = false;
};

class TmpStore {
public:
    TmpStore();
    ~TmpStore();
    TmpStore(const TmpStore&) = delete;
    TmpStore& operator=(const TmpStore&) = delete;

    // --- writing (pieces one after another) ---
    void begin_piece();
    void write(const char* p, size_t n);
    void write_line(const char* p, size_t n);   // appends the delimiter
    Piece end_piece();
    void finish_writing();              // closes the write descriptor

    // --- reading (pieces in the order they were written, each exactly once) ---
    void begin_read(const Piece& p);
    ssize_t read(char* p, size_t n);    // 0 = end of the piece
    void end_read();

    const std::string& dir() const { return dir_; }
    static int open_count();             // live stores (fd budget: 2 fds each)

private:
    void flush();
    std::string dir_;
    int wfd_ = -1, rfd_ = -1;
    // current piece being written
    bool writing_ = false;
    Piece cur_;
    int wout_ = -1;                      // wfd_ or pipe to the compressor
    int wpid_ = -1;
    size_t wstart_ = 0;
    std::vector<char> buf_;
    // current piece being read
    bool reading_ = false;
    Piece rp_;
    size_t rleft_ = 0;                   // uncompressed: bytes left; compressed: n/a
    int rin_ = -1;                       // pipe from the decompressor
    int rpid_ = -1;
    struct Feeder;
    std::unique_ptr<Feeder> feeder_;
};

} // namespace parsort
