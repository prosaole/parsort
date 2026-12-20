// io.cpp - input reading and output writing (M0 reference implementation).
#include "io.hpp"
#include "linescan.hpp"
#include "options.hpp"
#include "debug.hpp"
#include "phase.hpp"

#include <algorithm>
#include <omp.h>
#include <condition_variable>
#include <mutex>
#include <thread>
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
        {
            PhaseScope ph("alloc buffer");
            buf.resize(total + 1);     // +1: room for a supplied final delimiter (no zeroing)
        }
        bool fail = false;
        int err = 0;
        // Each thread reads its own byte range: the pages are first touched
        // (and so placed on the NUMA node) by the thread that reads them.
        size_t chunk = (total + (size_t)P - 1) / (size_t)P;
        std::vector<double> tt(P, 0);
        {
            PhaseScope ph("pread (parallel)");
#pragma omp parallel for num_threads(P) schedule(static, 1)
            for (int t = 0; t < P; ++t) {
                double t0 = now_wall();
                size_t lo = std::min(total, (size_t)t * chunk), hi = std::min(total, lo + chunk);
                while (lo < hi) {
                    ssize_t n = pread(fd, buf.data() + lo, std::min<size_t>(hi - lo, size_t(1) << 30), start + (off_t)lo);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) {
                        if (n < 0) { fail = true; err = errno; }
                        break;
                    }
                    lo += (size_t)n;
                }
                tt[t] = now_wall() - t0;
            }
        }
        phase_threads("pread (parallel)", tt);
        if (fail) die("read failed: %s: %s", name, strerror(err));
        buf.resize(total);
        // the file may have grown meanwhile: append any rest (rare; usually 0 bytes)
        if (lseek(fd, start + (off_t)total, SEEK_SET) >= 0) {
            char tmp[1 << 16];
            for (;;) {
                ssize_t n = read(fd, tmp, sizeof tmp);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) die("read failed: %s: %s", name, strerror(errno));
                if (n == 0) break;
                buf.insert(buf.end(), tmp, tmp + n);
            }
            return;
        }
    }
    PhaseScope ph("read (sequential: pipe/stdin)");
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

void split_lines(CharBuf& buf, LineVec& lines, int P, bool& has_nul) {
    const char eol = g_cfg.eolchar;
    char* base = buf.data();
    const size_t n = buf.size();
    if (n < (1u << 20) && !g_tiny_chunks) P = 1;
    std::vector<size_t> first(P + 1), count(P + 1, 0);
    const size_t chunk = (n + (size_t)P - 1) / (size_t)P;
    std::vector<double> tt(P, 0);
    PhaseScope ph1("split pass 1 (count)");
#pragma omp parallel for num_threads(P) schedule(static, 1)
    for (int t = 0; t < P; ++t) {
        double t0 = now_wall();
        size_t lo = std::min(n, (size_t)t * chunk), hi = std::min(n, lo + chunk);
        size_t s = lo;
        if (t > 0 && lo < n) {   // first line start >= lo
            if (base[lo - 1] != eol) {
                const char* e = (const char*)memchr(base + lo, eol, n - lo);
                s = e ? (size_t)(e - base) + 1 : n;
            }
        }
        first[t] = s;
        // lines starting in [s, hi): count delimiters in [s, end of the line at hi)
        size_t c = 0, end = hi;
        if (s < hi) {
            const char* e = (const char*)memchr(base + hi - 1, eol, n - (hi - 1));
            end = e ? (size_t)(e - base) + 1 : n;
            scan_lines(base + s, end - s, eol, [&](size_t, size_t) { ++c; });
        }
        count[t] = c;
        tt[t] = now_wall() - t0;
    }
    ph1.end();
    phase_threads("split pass 1 (count)", tt);
    std::vector<size_t> off(P + 1, 0);
    for (int t = 0; t < P; ++t) off[t + 1] = off[t] + count[t];
    size_t old = lines.size();
    {
        PhaseScope ph("alloc line array");
        lines.resize(old + off[P]);
    }
    std::atomic<bool> nul_seen{false};
    PhaseScope ph2("split pass 2 (lines, keys)");
#pragma omp parallel for num_threads(P) schedule(static, 1)
    for (int t = 0; t < P; ++t) {
        double t0 = now_wall();
        Line* out = lines.data() + old + off[t];
        const size_t cnt = count[t];
        if (cnt) {
            char* b0 = base + first[t];
            const bool keys = !g_cfg.keys.empty();
            size_t c = 0;
            // the span ends at the delimiter of this thread's last line
            size_t span = (size_t)n - first[t];
            if (t + 1 < P) span = std::min(span, first[t + 1] > first[t] ? first[t + 1] - first[t] : span);
            bool nl = scan_lines(b0, span, eol, [&](size_t s, size_t e) {
                if (c >= cnt) return;
                b0[e] = '\0';
                Line l{b0 + s, e - s, nullptr, nullptr};
                if (keys) init_line_keys(l);
                out[c++] = l;
            });
            if (nl) nul_seen = true;
        }
        tt[t] = now_wall() - t0;
    }
    ph2.end();
    phase_threads("split pass 2 (lines, keys)", tt);
    if (nul_seen) has_nul = true;
}

void read_inputs(const std::vector<std::string>& files, InputData& in, int P) {
    const char eol = g_cfg.eolchar;
    // GNU checks that every input is readable before doing anything else.
    std::vector<int> fds;
    PhaseScope ph_open("open inputs");
    for (const std::string& f : files) {
        int fd = (f == "-") ? STDIN_FILENO : open(f.c_str(), O_RDONLY);
        if (fd < 0) die("cannot read: %s: %s", f.c_str(), strerror(errno));
        fds.push_back(fd);
    }
    ph_open.end();
    for (size_t i = 0; i < files.size(); ++i) {
        PhaseScope ph_file("input file");
        auto buf = std::make_unique<CharBuf>();
        read_fd_all(fds[i], *buf, files[i].c_str(), P);
        if (fds[i] != STDIN_FILENO) close(fds[i]);
        if (buf->empty()) continue;
        if (buf->back() != eol) buf->push_back(eol);   // capacity has room (+1 above)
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

namespace {
struct LineAcc {
    const Line* lines;
    size_t len(size_t i) const { return lines[i].len; }
    const char* text(size_t i) const { return lines[i].text; }
    bool dup(size_t j) const { return compare(lines[j], lines[j - 1]) == 0; }
    // copy line + delimiter to DST (CAP bytes); returns bytes, 0 if it does not fit
    size_t copy(size_t i, char* dst, size_t cap, char eol) const {
        size_t l = lines[i].len;
        if (l + 1 > cap) return 0;
        memcpy(dst, lines[i].text, l);
        dst[l] = eol;
        return l + 1;
    }
};
// sorted C strings (zero-copy engine): no line array needed
struct PtrAcc {
    unsigned char* const* p;
    size_t len(size_t i) const { return strlen((const char*)p[i]); }
    const char* text(size_t i) const { return (const char*)p[i]; }
    bool dup(size_t) const { return false; }
    size_t copy(size_t i, char* dst, size_t cap, char eol) const {
        size_t l = strlen((const char*)p[i]);
        if (l + 1 > cap) return 0;
        memcpy(dst, p[i], l);
        dst[l] = eol;
        return l + 1;
    }
};
} // namespace

template <typename Acc>
void Output::emit_body(Acc& acc, size_t n, size_t start, int P) {
    const char eol = g_cfg.eolchar;
    const bool unique = g_cfg.unique;
    // Pipelined output: P worker threads copy consecutive segments of ~8 MiB
    // of lines into output buffers (in parallel, buffers reused so they stay
    // page-faulted); the calling thread only write()s finished segments in
    // order.  Workers stay at most WINDOW segments ahead of the writer.
    size_t sample = std::min<size_t>(n - start, 1000), sbytes = 0;
    for (size_t i = start; i < start + sample; ++i) sbytes += acc.len(i) + 1;
    const size_t SEG_BYTES = g_tiny_chunks ? 16 : (size_t(8) << 20);
    size_t K = std::max<size_t>(1, SEG_BYTES / std::max<size_t>(1, sbytes / std::max<size_t>(1, sample)));
    if (g_tiny_chunks) K = 3;
    const size_t nseg = (n - start + K - 1) / K;
    if (nseg <= 1) P = 1;
    const size_t WINDOW = (size_t)std::max(2, 2 * P);
    struct Seg { fvec<char>* buf = nullptr; size_t len = 0; bool ready = false; };
    std::vector<Seg> seg(nseg);
    std::mutex mtx;
    std::condition_variable cv_w, cv_r;
    size_t written = 0;            // segments written so far
    size_t next = 0;               // next segment to assemble
    // buffers are reused across emit calls (external sort emits each bucket)
    static std::vector<fvec<char>*> s_pool;
    std::vector<fvec<char>*>& pool = s_pool;
    double t_asm = 0, t_wait_w = 0;
    auto worker = [&]() {
        double my_asm = 0, my_wait = 0;
        std::unique_lock<std::mutex> lk(mtx);
        for (;;) {
            double t0 = now_wall();
            cv_w.wait(lk, [&] { return next >= nseg || next < written + WINDOW; });
            my_wait += now_wall() - t0;
            if (next >= nseg) break;
            size_t i = next++;
            fvec<char>* buf;
            if (!pool.empty()) { buf = pool.back(); pool.pop_back(); }
            else buf = new fvec<char>();          // kept until exit (pages stay touched)
            lk.unlock();
            t0 = now_wall();
            size_t lo = start + i * K, hi = std::min(n, lo + K);
            // one pass per line: copy and measure at the same time
            {
                size_t want = std::min<size_t>(SEG_BYTES, (sbytes / std::max<size_t>(1, sample) + 1) * (hi - lo)) + (1u << 16);
                if (buf->size() < want) buf->resize(want);
            }
            char* o = buf->data();
            for (size_t j = lo; j < hi; ++j) {
                // -u keeps the first line of each run of equal lines.  The
                // previous line is equal to the last kept one, so comparing
                // with the predecessor is equivalent to GNU's saved_line.
                if (unique && j > start && acc.dup(j)) continue;
                size_t w;
                while ((w = acc.copy(j, o, buf->data() + buf->size() - o, eol)) == 0) {
                    size_t used = (size_t)(o - buf->data());
                    buf->resize(buf->size() * 2);
                    o = buf->data() + used;
                }
                o += w;
            }
            my_asm += now_wall() - t0;
            lk.lock();
            seg[i].buf = buf;
            seg[i].len = (size_t)(o - buf->data());
            seg[i].ready = true;
            cv_r.notify_one();
        }
        t_asm += my_asm;
        t_wait_w += my_wait;
    };
    // Regular output file (not O_APPEND) and no -u: segment offsets are known
    // from a parallel prefix sum of line lengths, so every worker pwrite()s its
    // own segment at its own offset - no serial writer at all.  (Seeking in
    // the output file is fine; only $TMPDIR is restricted to sequential I/O.)
    {
        struct stat st;
        int fl = fcntl(fd_, F_GETFL);
        off_t base_off = lseek(fd_, 0, SEEK_CUR);
        const char* pw = getenv("PARSORT_PWRITE");
        bool use_pwrite = !unique && fstat(fd_, &st) == 0 && S_ISREG(st.st_mode) && fl >= 0 &&
                          !(fl & O_APPEND) && base_off >= 0 && !(pw && !strcmp(pw, "0")) && nseg > 1;
        if (use_pwrite) {
            double p0 = now_wall(), pc0 = now_cpu();
            std::vector<size_t> sb(nseg + 1, 0);
#pragma omp parallel for num_threads(P) schedule(static)
            for (size_t i = 0; i < nseg; ++i) {
                size_t lo = start + i * K, hi = std::min(n, lo + K), b = 0;
                for (size_t j = lo; j < hi; ++j) b += acc.len(j) + 1;
                sb[i + 1] = b;
            }
            for (size_t i = 0; i < nseg; ++i) sb[i + 1] += sb[i];
            std::vector<fvec<char>> bufs(P);
            std::atomic<size_t> nexts{0};
            std::atomic<bool> fail{false};
            std::atomic<int> err{0};
            std::vector<double> tt(P, 0);
#pragma omp parallel num_threads(P)
            {
                int t = omp_get_thread_num();
                double t0 = now_wall();
                fvec<char>& buf = bufs[t];
                for (size_t i; (i = nexts.fetch_add(1)) < nseg && !fail;) {
                    size_t lo = start + i * K, hi = std::min(n, lo + K);
                    size_t bytes = sb[i + 1] - sb[i];
                    if (buf.size() < bytes) buf.resize(bytes);
                    char* o = buf.data();
                    for (size_t j = lo; j < hi; ++j) {
                        memcpy(o, acc.text(j), acc.len(j));
                        o += acc.len(j);
                        *o++ = eol;
                    }
                    size_t done = 0;
                    while (done < bytes) {
                        ssize_t w = pwrite(fd_, buf.data() + done, bytes - done, base_off + (off_t)(sb[i] + done));
                        if (w < 0 && errno == EINTR) continue;
                        if (w < 0) { err = errno; fail = true; break; }
                        done += (size_t)w;
                    }
                }
                tt[t] = now_wall() - t0;
            }
            if (fail) die("write failed: %s: %s", name_, strerror(err.load()));
            lseek(fd_, base_off + (off_t)sb[nseg], SEEK_SET);
            phase_add("parallel pwrite (assemble + pwrite per thread)", now_wall() - p0, now_cpu() - pc0, 0);
            phase_threads("parallel pwrite (assemble + pwrite per thread)", tt);
            return;
        }
    }
    double w0 = now_wall(), c0 = now_cpu();
    std::vector<std::thread> th;
    for (int t = 0; t < P; ++t) th.emplace_back(worker);
    double t_write = 0, t_wait = 0;
    for (size_t i = 0; i < nseg; ++i) {
        fvec<char>* buf;
        size_t len;
        {
            double t0 = now_wall();
            std::unique_lock<std::mutex> lk(mtx);
            cv_r.wait(lk, [&] { return seg[i].ready; });
            buf = seg[i].buf;
            len = seg[i].len;
            t_wait += now_wall() - t0;
        }
        double t0 = now_wall();
        write_all(buf->data(), len);
        t_write += now_wall() - t0;
        std::lock_guard<std::mutex> lk(mtx);
        pool.push_back(buf);
        ++written;
        cv_w.notify_all();
    }
    for (auto& t : th) t.join();
    phase_add("output pipeline (assemble || write)", now_wall() - w0, now_cpu() - c0, 0);
    phase_add("writer: write() syscalls", t_write, -1, 0);
    phase_add("writer: wait for segments", t_wait, -1, 0);
    phase_add("workers: assemble (sum)", t_asm, -1, 0);
    phase_add("workers: wait for window (sum)", t_wait_w, -1, 0);
}

void Output::emit(const Line* lines, size_t n, int P) {
    if (n == 0) return;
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
    LineAcc acc{lines};
    emit_body(acc, n, start, P);
    if (unique) save(lines[n - 1]);
}

void Output::close_output() {
    if (outfile_ && fd_ >= 0) {
        if (::close(fd_) != 0) die("close failed: %s: %s", outfile_, strerror(errno));
        fd_ = -1;
    }
}

void write_output(const LineVec& lines, const char* outfile, int P) {
    PhaseScope ph("output");
    Output out(outfile);
    out.emit(lines.data(), lines.size(), P);
    out.close_output();
}

} // namespace parsort

namespace parsort {
void Output::emit_cstrings(unsigned char* const* ptrs, size_t n, int P) {
    if (n == 0) return;
    PtrAcc acc{ptrs};
    emit_body(acc, n, 0, P);
}
} // namespace parsort
