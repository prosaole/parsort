// piperead.cpp - pipelined input: one serial reader, everything else parallel.
//
//   reader (calling thread):  take a pre-touched block buffer, copy the carried
//       partial line to its front, read() until the block is full, memrchr()
//       the last delimiter, hand the block to the workers, keep the tail as the
//       carry for the next block.  Nothing else.
//   workers (P threads):      allocate + first-touch block buffers ahead of the
//       reader (page faults and NUMA placement happen in the workers), and
//       split finished blocks into lines (NUL check, first-key positions)
//       while the reader continues.
//   regular files:            the workers also pread() the blocks, in parallel,
//       at offsets handed out in order, into the buffers they touched; the
//       serial part is then only: take the next block, put the carried partial
//       line in front of it (headroom), memrchr() the last delimiter.
//   afterwards:               per-block line arrays are copied into the global
//       line array in parallel at prefix-summed offsets (one entry per block).
#include "piperead.hpp"
#include "linescan.hpp"
#include "options.hpp"
#include "phase.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace parsort {

namespace {

struct Block {
    std::unique_ptr<CharBuf> buf;
    size_t start = 0;        // data begins at buf->data() + start
    size_t len = 0;          // bytes used (ends with the delimiter)
    LineVec lines;
    bool has_nul = false;
};

// split one block on the calling thread (no phase bookkeeping: worker thread)
void split_block(Block& b) {
    const char eol = g_cfg.eolchar;
    char* base = b.buf->data() + b.start;
    const size_t n = b.len;
    const bool keys = !g_cfg.keys.empty();
    // one fused SIMD pass: find delimiters, NUL-terminate, fill the line array
    size_t cap = count_eol(base, n, eol) + 1, cnt = 0;
    b.lines.resize(cap);
    Line* out = b.lines.data();
    b.has_nul = scan_lines(base, n, eol, [&](size_t s, size_t e) {
        if (cnt == cap) { cap *= 2; b.lines.resize(cap); out = b.lines.data(); }
        base[e] = '\0';
        Line l{base + s, e - s, nullptr, nullptr};
        if (keys) init_line_keys(l);
        out[cnt++] = l;
    }) || b.has_nul;
    b.lines.resize(cnt);
}

void touch(CharBuf& b) {
    char* p = b.data();
    size_t n = b.size();
    for (size_t i = 0; i < n; i += 4096) p[i] = 0;
}

} // namespace

PipeReader::PipeReader(const std::vector<std::string>& files) : files_(files) {
    // open everything first (GNU checks all inputs before reading)
    for (const std::string& f : files) {
        int fd = (f == "-") ? STDIN_FILENO : open(f.c_str(), O_RDONLY);
        if (fd < 0) die("cannot read: %s: %s", f.c_str(), strerror(errno));
        fds_.push_back(fd);
        struct stat st;
        int64_t pos = -1, sz = 0;
        const char* m = getenv("PARSORT_READ");
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && !(m && !strcmp(m, "serial"))) {
            off_t o = lseek(fd, 0, SEEK_CUR);
            if (o >= 0) { pos = o; sz = st.st_size; }
#ifdef POSIX_FADV_SEQUENTIAL
            posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
        }
        pos_.push_back(pos);
        size_.push_back(sz);
    }
}

bool PipeReader::at_end() const { return fi_ >= fds_.size() && carry_.empty(); }

bool PipeReader::read_chunk(InputData& in, int P, size_t limit) {
    const char eol = g_cfg.eolchar;
    if (at_end()) return false;
    size_t block_size = g_tiny_chunks ? 64 : (size_t(16) << 20);
    if (limit != SIZE_MAX) block_size = std::max<size_t>(64, std::min(block_size, limit / 4 + 1));
    if (!g_tiny_chunks && fi_ < fds_.size() && pos_[fi_] >= 0) {
        // regular file: enough blocks that the last ones do not serialize the split
        int64_t rest = size_[fi_] - pos_[fi_];
        size_t want = (size_t)std::max<int64_t>(1, rest / (8 * std::max(1, P)));
        block_size = std::min(block_size, std::max<size_t>(size_t(1) << 20, want));
    }
    std::vector<int>& fds = fds_;
    const std::vector<std::string>& files = files_;
    std::vector<char>& carry = carry_;
    size_t got = 0;   // bytes submitted in this chunk
    std::mutex mtx;
    std::condition_variable cv_free, cv_work, cv_done;
    std::deque<std::unique_ptr<CharBuf>> free_bufs;     // touched, ready for the reader
    std::deque<Block*> work;                            // blocks to split
    std::vector<std::unique_ptr<Block>> blocks;         // in input order
    size_t outstanding = 0;                             // blocks not yet split
    bool reader_done = false;
    const size_t want_free = (size_t)std::max(2, P);    // buffers prepared ahead
    size_t preparing = 0;
    std::atomic<double> t_touch{0}, t_split{0}, t_pread{0};
    // parallel pread state (regular files), protected by mtx
    struct Filled { std::unique_ptr<CharBuf> buf; size_t n; int err; bool short_read; };
    const size_t HEAD = g_tiny_chunks ? 64 : (size_t(256) << 10);   // room for the carry
    bool pf_on = false;
    size_t pf_fi = 0;
    int64_t pf_next = 0, pf_end = 0, pf_stop = 0;
    uint64_t pf_seq = 0, pf_take = 0;
    std::map<uint64_t, Filled> filled;

    auto worker = [&]() {
        std::unique_lock<std::mutex> lk(mtx);
        for (;;) {
            // the reader is starving: preparing a buffer has priority
            bool starving = !reader_done && preparing == 0 &&
                            (pf_on ? (filled.count(pf_take) == 0 && pf_next < pf_stop) : free_bufs.empty());
            if (!work.empty() && !starving) {
                Block* b = work.front();
                work.pop_front();
                lk.unlock();
                double t0 = now_wall();
                split_block(*b);
                double d = now_wall() - t0;
                double cur = t_split.load();
                while (!t_split.compare_exchange_weak(cur, cur + d)) {}
                lk.lock();
                if (--outstanding == 0 && reader_done) cv_done.notify_all();
                continue;
            }
            // regular file: prepare AND fill the next block (parallel pread)
            if (!reader_done && pf_on && pf_next < pf_stop && filled.size() + preparing < want_free) {
                ++preparing;
                uint64_t seq = pf_seq++;
                int64_t off = pf_next;
                size_t len = (size_t)std::min<int64_t>((int64_t)block_size, pf_end - off);
                pf_next += (int64_t)len;
                int fd = fds[pf_fi];
                lk.unlock();
                double t0 = now_wall();
                auto buf = std::make_unique<CharBuf>();
                buf->resize(HEAD + len + 1);
                touch(*buf);
                double d = now_wall() - t0;
                double cur = t_touch.load();
                while (!t_touch.compare_exchange_weak(cur, cur + d)) {}
                t0 = now_wall();
                size_t got_b = 0;
                int err = 0;
                while (got_b < len) {
                    ssize_t r = pread(fd, buf->data() + HEAD + got_b, len - got_b, off + (int64_t)got_b);
                    if (r < 0 && errno == EINTR) continue;
                    if (r < 0) { err = errno; break; }
                    if (r == 0) break;    // file shrank
                    got_b += (size_t)r;
                }
                d = now_wall() - t0;
                cur = t_pread.load();
                while (!t_pread.compare_exchange_weak(cur, cur + d)) {}
                lk.lock();
                --preparing;
                filled[seq] = Filled{std::move(buf), got_b, err, got_b < len};
                cv_free.notify_all();
                continue;
            }
            if (!reader_done && !pf_on && free_bufs.size() + preparing < want_free) {
                ++preparing;
                lk.unlock();
                double t0 = now_wall();
                auto buf = std::make_unique<CharBuf>();
                buf->resize(block_size + 1);      // +1: room for a supplied final delimiter
                touch(*buf);                      // first touch in this worker thread
                double d = now_wall() - t0;
                double cur = t_touch.load();
                while (!t_touch.compare_exchange_weak(cur, cur + d)) {}
                lk.lock();
                --preparing;
                free_bufs.push_back(std::move(buf));
                cv_free.notify_one();
                continue;
            }
            if (reader_done && work.empty()) break;
            cv_work.wait(lk);
        }
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < P; ++t) threads.emplace_back(worker);

    // ---- the serial reader -------------------------------------------------
    double t_read = 0, t_wait = 0, t_carry = 0;
    double r0 = now_wall(), rc0 = now_cpu();
    auto get_buf = [&]() {
        double t0 = now_wall();
        std::unique_lock<std::mutex> lk(mtx);
        cv_work.notify_all();             // make workers prepare buffers
        cv_free.wait(lk, [&] { return !free_bufs.empty(); });
        auto b = std::move(free_bufs.front());
        free_bufs.pop_front();
        cv_work.notify_all();
        t_wait += now_wall() - t0;
        return b;
    };
    auto submit_at = [&](std::unique_ptr<CharBuf> buf, size_t start, size_t len) {
        auto blk = std::make_unique<Block>();
        blk->buf = std::move(buf);
        blk->start = start;
        blk->len = len;
        Block* raw = blk.get();
        std::lock_guard<std::mutex> lk(mtx);
        blocks.push_back(std::move(blk));
        work.push_back(raw);
        ++outstanding;
        cv_work.notify_one();
    };
    auto submit = [&](std::unique_ptr<CharBuf> buf, size_t len) { submit_at(std::move(buf), 0, len); };

    while (fi_ < fds.size() && got < limit) {
        size_t fi = fi_;
        int fd = fds[fi];
        bool eof = false;
        if (pos_[fi] >= 0) {
            // ---- regular file: blocks are pread() by the workers -------------
            {
                std::lock_guard<std::mutex> lk(mtx);
                pf_on = true;
                pf_fi = fi;
                pf_next = pos_[fi];
                pf_end = size_[fi];
                // do not read ahead much past this chunk
                pf_stop = std::min<int64_t>(pf_end, pos_[fi] + (int64_t)std::min<size_t>(
                                                       limit - got + 2 * block_size, (size_t)INT64_MAX / 2));
                pf_seq = pf_take = 0;
                cv_work.notify_all();
            }
            while (got < limit) {
                Filled f;
                {
                    double t0 = now_wall();
                    std::unique_lock<std::mutex> lk(mtx);
                    if (pf_take == pf_seq && pf_next >= pf_end) { eof = true; break; }
                    if (pf_take == pf_seq && pf_next >= pf_stop) pf_stop = std::min(pf_end, pf_next + (int64_t)block_size);
                    cv_work.notify_all();
                    cv_free.wait(lk, [&] { return filled.count(pf_take) > 0; });
                    f = std::move(filled[pf_take]);
                    filled.erase(pf_take);
                    ++pf_take;
                    // keep reading ahead while the chunk is not complete
                    pf_stop = std::min<int64_t>(pf_end, std::max(pf_stop, pf_next + (int64_t)block_size));
                    if (got + f.n + carry.size() >= limit) pf_stop = pf_next;   // enough for this chunk
                    t_wait += now_wall() - t0;
                }
                if (f.err) die("read failed: %s: %s", files[fi].c_str(), strerror(f.err));
                pos_[fi] += (int64_t)f.n;
                bool last = f.short_read || pos_[fi] >= pf_end;
                double tc = now_wall();
                size_t c = carry.size(), start, used;
                std::unique_ptr<CharBuf> buf;
                if (c <= HEAD) {
                    buf = std::move(f.buf);
                    start = HEAD - c;
                    memcpy(buf->data() + start, carry.data(), c);
                } else {   // a line longer than the headroom
                    buf = std::make_unique<CharBuf>();
                    buf->resize(c + f.n + 1);
                    memcpy(buf->data(), carry.data(), c);
                    memcpy(buf->data() + c, f.buf->data() + HEAD, f.n);
                    start = 0;
                }
                used = c + f.n;
                carry.clear();
                char* d = buf->data() + start;
                if (used == 0) { t_carry += now_wall() - tc; if (last) { eof = true; break; } continue; }
                if (last) {
                    if (d[used - 1] != eol) d[used++] = eol;   // room: +1
                    got += used;
                    t_carry += now_wall() - tc;
                    submit_at(std::move(buf), start, used);
                    eof = true;
                    break;
                }
                const char* e = (const char*)memrchr(d, eol, used);
                if (!e) { carry.assign(d, d + used); t_carry += now_wall() - tc; continue; }
                size_t cut = (size_t)(e - d) + 1;
                carry.assign(d + cut, d + used);
                t_carry += now_wall() - tc;
                got += cut;
                submit_at(std::move(buf), start, cut);
            }
            {
                // blocks read ahead but not used (chunk complete): drop them,
                // pos_ stays at the first unconsumed byte
                std::unique_lock<std::mutex> lk(mtx);
                pf_on = false;
                cv_free.wait(lk, [&] { return preparing == 0; });
                filled.clear();
            }
            if (eof) {
                if (fd != STDIN_FILENO) close(fd);
                ++fi_;
            }
            continue;
        }
        while (!eof && got < limit) {
            auto buf = get_buf();
            double tc = now_wall();
            size_t used = carry.size();
            if (used >= block_size) {             // a line longer than a block: grow
                buf->resize(used + block_size + 1);
            }
            memcpy(buf->data(), carry.data(), used);
            carry.clear();
            t_carry += now_wall() - tc;
            size_t cap = buf->size() - 1;
            double t0 = now_wall();
            while (used < cap) {
                ssize_t r = read(fd, buf->data() + used, cap - used);
                if (r < 0 && errno == EINTR) continue;
                if (r < 0) die("read failed: %s: %s", files[fi].c_str(), strerror(errno));
                if (r == 0) { eof = true; break; }
                used += (size_t)r;
            }
            t_read += now_wall() - t0;
            if (used == 0) {   // nothing (file ended at a block boundary): give the buffer back
                std::lock_guard<std::mutex> lk(mtx);
                free_bufs.push_front(std::move(buf));
                break;
            }
            if (eof) {
                if (buf->data()[used - 1] != eol) buf->data()[used++] = eol;   // room: +1
                got += used;
                submit(std::move(buf), used);
                break;
            }
            tc = now_wall();
            const char* e = (const char*)memrchr(buf->data(), eol, used);
            if (!e) {          // no delimiter in the whole block: carry everything
                carry.assign(buf->data(), buf->data() + used);
                std::lock_guard<std::mutex> lk(mtx);
                free_bufs.push_front(std::move(buf));
                t_carry += now_wall() - tc;
                continue;
            }
            size_t cut = (size_t)(e - buf->data()) + 1;
            carry.assign(buf->data() + cut, buf->data() + used);
            t_carry += now_wall() - tc;
            got += cut;
            submit(std::move(buf), cut);
        }
        if (eof) {
            if (fd != STDIN_FILENO) close(fd);
            ++fi_;
        }
    }
    {
        std::unique_lock<std::mutex> lk(mtx);
        reader_done = true;
        cv_work.notify_all();
        double t0 = now_wall();
        cv_done.wait(lk, [&] { return outstanding == 0; });
        phase_add("wait for workers after EOF", now_wall() - t0, -1, 0);
    }
    for (auto& t : threads) t.join();
    phase_add("reader: read() syscalls", t_read, -1, 0);
    phase_add("workers: pread (sum, regular files)", t_pread.load(), -1, 0);
    phase_add("reader: wait for free buffer", t_wait, -1, 0);
    phase_add("reader: carry copy + memrchr", t_carry, -1, 0);
    phase_add("workers: alloc + first-touch (sum)", t_touch.load(), -1, 0);
    phase_add("workers: split lines (sum)", t_split.load(), -1, 0);
    phase_add("reader pipeline total", now_wall() - r0, now_cpu() - rc0, 0);

    // ---- per-block line arrays -> one line array (parallel copy) -----------
    PhaseScope ph("gather line arrays (parallel)");
    std::vector<size_t> off(blocks.size() + 1, 0);
    for (size_t i = 0; i < blocks.size(); ++i) off[i + 1] = off[i] + blocks[i]->lines.size();
    size_t old = in.lines.size();
    in.lines.resize(old + off.back());
#pragma omp parallel for num_threads(P) schedule(dynamic, 1)
    for (size_t i = 0; i < blocks.size(); ++i) {
        Block& b = *blocks[i];
        std::copy(b.lines.begin(), b.lines.end(), in.lines.begin() + old + off[i]);
        LineVec().swap(b.lines);              // freed in parallel
    }
    for (auto& b : blocks) {
        if (b->has_nul) in.has_nul = true;
        in.buffers.push_back(std::move(b->buf));
    }
    return got > 0;
}

void read_inputs_pipelined(const std::vector<std::string>& files, InputData& in, int P) {
    PipeReader r(files);
    r.read_chunk(in, P, SIZE_MAX);
}

} // namespace parsort
