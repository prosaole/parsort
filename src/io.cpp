// io.cpp - input reading and output writing (M0 reference implementation).
#include "io.hpp"
#include "options.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace parsort {

static void read_fd_all(int fd, std::vector<char>& buf, const char* name) {
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
        buf.reserve((size_t)st.st_size + 1);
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

void read_inputs(const std::vector<std::string>& files, InputData& in) {
    const char eol = g_cfg.eolchar;
    // GNU checks that every input is readable before doing anything else.
    std::vector<int> fds;
    for (const std::string& f : files) {
        int fd = (f == "-") ? STDIN_FILENO : open(f.c_str(), O_RDONLY);
        if (fd < 0) die("cannot read: %s: %s", f.c_str(), strerror(errno));
        fds.push_back(fd);
    }
    for (size_t i = 0; i < files.size(); ++i) {
        auto buf = std::make_unique<std::vector<char>>();
        read_fd_all(fds[i], *buf, files[i].c_str());
        if (fds[i] != STDIN_FILENO) close(fds[i]);
        if (buf->empty()) continue;
        if (buf->back() != eol) buf->push_back(eol);
        char* p = buf->data();
        char* end = p + buf->size();
        while (p < end) {
            char* e = (char*)memchr(p, eol, end - p);   // always found
            *e = '\0';
            Line l{p, (size_t)(e - p), nullptr, nullptr};
            init_line_keys(l);
            in.lines.push_back(l);
            p = e + 1;
        }
        in.buffers.push_back(std::move(buf));
    }
}

namespace {
struct OutBuf {
    int fd;
    const char* name;
    std::vector<char> buf;
    explicit OutBuf(int f, const char* n) : fd(f), name(n) { buf.reserve(1u << 20); }
    void flush() {
        const char* p = buf.data();
        size_t n = buf.size();
        while (n) {
            ssize_t w = write(fd, p, n);
            if (w < 0) {
                if (errno == EINTR) continue;
                die("write failed: %s: %s", name, strerror(errno));
            }
            p += w; n -= (size_t)w;
        }
        buf.clear();
    }
    void put(const char* s, size_t n, char eol) {
        if (buf.size() + n + 1 > buf.capacity() && !buf.empty()) flush();
        buf.insert(buf.end(), s, s + n);
        buf.push_back(eol);
        if (buf.size() >= (1u << 20)) flush();
    }
};
} // namespace

void write_output(const std::vector<Line>& lines, const char* outfile) {
    int fd = STDOUT_FILENO;
    const char* name = "standard output";
    if (outfile) {
        fd = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) die("open failed: %s: %s", outfile, strerror(errno));
        name = outfile;
    }
    OutBuf out(fd, name);
    const Line* saved = nullptr;
    for (const Line& l : lines) {
        if (g_cfg.unique) {
            if (saved && compare(l, *saved) == 0) continue;
            saved = &l;
        }
        out.put(l.text, l.len, g_cfg.eolchar);
    }
    out.flush();
    if (outfile && close(fd) != 0) die("close failed: %s: %s", outfile, strerror(errno));
}

} // namespace parsort
