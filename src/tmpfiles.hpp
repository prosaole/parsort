// tmpfiles.hpp - temporary files for the external sort.
//
// * files are created round-robin in the -T directories (or $TMPDIR, /tmp);
// * every file is written once from start to end and read once from start to
//   end (no seeks), optionally through --compress-program (PROG / PROG -d,
//   one child process per open file, like GNU sort);
// * all files are unlinked at exit and on fatal signals; compressor children
//   are killed on signals.
#pragma once
#include "compare.hpp"
#include <string>
#include <vector>

namespace parsort {

void tmp_init(const std::vector<std::string>& dirs, const char* compress_program);
void tmp_cleanup();                     // unlink all remaining temporary files

struct TmpFile {
    std::string path;
    bool compressed = false;
    size_t bytes = 0;                   // uncompressed payload
    size_t lines = 0;
};

// Sequential writer for a new temporary file.
class TmpWriter {
public:
    TmpWriter();
    ~TmpWriter();
    void write(const char* p, size_t n);
    void write_line(const char* p, size_t n);   // appends the delimiter
    TmpFile finish();
private:
    void flush();
    TmpFile f_;
    int fd_ = -1;          // file or pipe to the compressor
    int pid_ = -1;
    std::vector<char> buf_;
};

// Sequential reader of a temporary file (through PROG -d if compressed).
class TmpReader {
public:
    explicit TmpReader(const TmpFile& f);
    ~TmpReader();
    ssize_t read(char* p, size_t n);   // 0 = end; dies on errors
    void finish();                      // reap decompressor, check status
private:
    TmpFile f_;
    int fd_ = -1;
    int pid_ = -1;
};

void tmp_remove(const TmpFile& f);      // unlink (and forget) a temporary file

} // namespace parsort
