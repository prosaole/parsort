// io.cpp - input reading and output writing (M0 reference implementation).
#include "io.hpp"
#include "options.hpp"
#include "debug.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace parsort {

// Read a whole fd.  Regular files are read with parallel pread() (P threads,
// disjoint byte ranges); pipes/ttys are read sequentially in large blocks.
static void read_fd_all(int fd, CharBuf& buf, const char* name, int P) {
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        off_t start = lseek(fd, 0, SEEK_CUR);
        if (start < 0) start = 0;
        size_t total = (size_t)(st.st_size > start ? st.st_size - start : 0);
        buf.resize(total + 1);     // +1: room for a supplied final delimiter
        bool fail = false;
        int err = 0;
        size_t chunk = (total + (size_t)P - 1) / (size_t)P;
#pragma omp parallel for num_threads(P) schedule(static, 1)
        for (int t = 0; t < P; ++t) {
            size_t lo = (size_t)t * chunk, hi = std::min(total, lo + chunk);
            while (lo < hi) {
                ssize_t n = pread(fd, buf.data() + lo, hi - lo, start + (off_t)lo);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) {
                    if (n < 0) { fail = true; err = errno; }
                    break;
                }
                lo += (size_t)n;
            }
        }
        if (fail) die("read failed: %s: %s", name, strerror(err));
        buf.resize(total);
        // the file may have grown meanwhile: read any rest sequentially
        lseek(fd, start + (off_t)total, SEEK_SET);
    }
    size_t pos = buf.size();
    for (;;) {
        if (buf.capacity() - pos < (1u << 16)) buf.reserve(std::max(buf.capacity() * 2, pos + (1u << 20)));
        buf.resize(buf.capacity());
        ssize_t n = read(fd, buf.data() + pos, buf.size() - pos);
        if (n < 0) {
            if (errno == EINTR) continue;
            die("read failed: %s: %s", name, strerror(errno));
        }
        if (n == 0) break;
        pos += (size_t)n;
    }
    buf.resize(pos);
}

// Split BUF (which ends with EOL) into lines in parallel.  Pass 1 (read only)
// finds each thread's first line start and counts lines; pass 2 writes the
// Line descriptors at prefix-summed positions, replaces delimiters by NUL and
// precomputes the first key position.
void split_lines(CharBuf& buf, LineVec& lines, int P, bool& has_nul) {
    const char eol = g_cfg.eolchar;
    char* base = buf.data();
    const size_t n = buf.size();
    if (n < (1u << 20) && !g_tiny_chunks) P = 1;
    std::vector<size_t> first(P + 1), count(P + 1, 0);
    const size_t chunk = (n + (size_t)P - 1) / (size_t)P;
#pragma omp parallel for num_threads(P) schedule(static, 1)
    for (int t = 0; t < P; ++t) {
        size_t lo = std::min(n, (size_t)t * chunk), hi = std::min(n, lo + chunk);
        size_t s = lo;
        if (t > 0 && lo < n) {   // first line start >= lo
            if (base[lo - 1] != eol) {
                const char* e = (const char*)memchr(base + lo, eol, n - lo);
                s = e ? (size_t)(e - base) + 1 : n;
            }
        }
        first[t] = s;
        size_t c = 0, p = s;
        while (p < hi) {
            const char* e = (const char*)memchr(base + p, eol, n - p);
            ++c;
            p = (size_t)(e - base) + 1;
        }
        count[t] = c;
    }
    std::vector<size_t> off(P + 1, 0);
    for (int t = 0; t < P; ++t) off[t + 1] = off[t] + count[t];
    size_t old = lines.size();
    lines.resize(old + off[P]);
    std::atomic<bool> nul_seen{false};
#pragma omp parallel for num_threads(P) schedule(static, 1)
    for (int t = 0; t < P; ++t) {
        Line* out = lines.data() + old + off[t];
        size_t p = first[t];
        for (size_t c = 0; c < count[t]; ++c) {
            char* e = (char*)memchr(base + p, eol, n - p);
            if (eol != '\0' && memchr(base + p, '\0', e - (base + p))) nul_seen = true;
            *e = '\0';
            Line l{base + p, (size_t)(e - (base + p)), nullptr, nullptr};
            init_line_keys(l);
            out[c] = l;
            p = (size_t)(e - base) + 1;
        }
    }
    if (nul_seen) has_nul = true;
}

void read_inputs(const std::vector<std::string>& files, InputData& in, int P) {
    const char eol = g_cfg.eolchar;
    // GNU checks that every input is readable before doing anything else.
    std::vector<int> fds;
    for (const std::string& f : files) {
        int fd = (f == "-") ? STDIN_FILENO : open(f.c_str(), O_RDONLY);
        if (fd < 0) die("cannot read: %s: %s", f.c_str(), strerror(errno));
        fds.push_back(fd);
    }
    for (size_t i = 0; i < files.size(); ++i) {
        auto buf = std::make_unique<CharBuf>();
        read_fd_all(fds[i], *buf, files[i].c_str(), P);
        if (fds[i] != STDIN_FILENO) close(fds[i]);
        if (buf->empty()) continue;
        if (buf->back() != eol) buf->push_back(eol);
        split_lines(*buf, in.lines, P, in.has_nul);
        in.buffers.push_back(std::move(buf));
    }
}


// Output: the sorted lines are cut into rounds of P blocks; P threads assemble
// their blocks (memcpy + -u filtering) in parallel, then one writer thread
// writes the blocks in order (sequential output, no seeks).
Output::Output(const char* outfile) : outfile_(outfile) {
    if (outfile) {
        fd_ = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd_ < 0) die("open failed: %s: %s", outfile, strerror(errno));
        name_ = outfile;
    }
}

void Output::write_all(const char* p, size_t len) {
    while (len) {
        ssize_t w = write(fd_, p, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            die("write failed: %s: %s", name_, strerror(errno));
        }
        p += w; len -= (size_t)w;
    }
}

// is LINE a duplicate of the previously emitted line (-u)?
bool Output::dup_of_saved(const Line& l) {
    return have_saved_ && compare(l, saved_) == 0;
}

void Output::save(const Line& l) {
    saved_text_.assign(l.text, l.len);
    saved_text_.push_back('\0');
    saved_ = Line{saved_text_.data(), l.len, nullptr, nullptr};
    init_line_keys(saved_);
    have_saved_ = true;
}

void Output::emit(const Line* lines, size_t n, int P) {
    if (n == 0) return;
    const char eol = g_cfg.eolchar;
    const bool unique = g_cfg.unique;
    if (g_debug && !outfile_) {   // GNU: debug annotations only on standard output
        std::string o;
        for (size_t i = 0; i < n; ++i) {
            if (unique) {
                if (dup_of_saved(lines[i])) continue;
                save(lines[i]);
            }
            debug_line_output(o, lines[i]);
            if (o.size() > (1u << 20)) { write_all(o.data(), o.size()); o.clear(); }
        }
        write_all(o.data(), o.size());
        return;
    }
    size_t start = 0;
    if (unique) {   // first line: compare with the last line of the previous emit
        if (dup_of_saved(lines[0])) {
            // skip all leading lines equal to the saved one
            while (start < n && compare(lines[start], saved_) == 0) ++start;
            if (start == n) return;
        }
    }
    const size_t BLOCK = g_tiny_chunks ? 3 : (1u << 16);   // lines per block
    if (n < 4 * BLOCK && !g_tiny_chunks) P = 1;
    std::vector<std::vector<char>> blocks(P);
    for (size_t base = start; base < n; base += BLOCK * (size_t)P) {
#pragma omp parallel for num_threads(P) schedule(static, 1)
        for (int t = 0; t < P; ++t) {
            size_t lo = std::min(n, base + (size_t)t * BLOCK), hi = std::min(n, lo + BLOCK);
            std::vector<char>& b = blocks[t];
            b.clear();
            size_t bytes = 0;
            for (size_t i = lo; i < hi; ++i) bytes += lines[i].len + 1;
            b.reserve(bytes);
            for (size_t i = lo; i < hi; ++i) {
                // -u keeps the first line of each run of equal lines.  The
                // previous line is equal to the last kept one, so comparing
                // with the predecessor is equivalent to GNU's saved_line.
                if (unique && i > start && compare(lines[i], lines[i - 1]) == 0) continue;
                b.insert(b.end(), lines[i].text, lines[i].text + lines[i].len);
                b.push_back(eol);
            }
        }
        for (int t = 0; t < P; ++t) write_all(blocks[t].data(), blocks[t].size());
    }
    if (unique) save(lines[n - 1]);
}

void Output::close_output() {
    if (outfile_ && fd_ >= 0) {
        if (::close(fd_) != 0) die("close failed: %s: %s", outfile_, strerror(errno));
        fd_ = -1;
    }
}

void write_output(const LineVec& lines, const char* outfile, int P) {
    Output out(outfile);
    out.emit(lines.data(), lines.size(), P);
    out.close_output();
}

} // namespace parsort
