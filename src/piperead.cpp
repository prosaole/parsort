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
//   afterwards:               per-block line arrays are copied into the global
//       line array in parallel at prefix-summed offsets (one entry per block).
#include "piperead.hpp"
#include "options.hpp"
#include "phase.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace parsort {

namespace {

struct Block {
    std::unique_ptr<CharBuf> buf;
    size_t len = 0;          // bytes used (ends with the delimiter)
    LineVec lines;
    bool has_nul = false;
};

// split one block on the calling thread (no phase bookkeeping: worker thread)
void split_block(Block& b) {
    const char eol = g_cfg.eolchar;
    char* base = b.buf->data();
    const size_t n = b.len;
    size_t cnt = 0;
    for (const char* p = base; p < base + n;) {
        const char* e = (const char*)memchr(p, eol, base + n - p);
        ++cnt;
        p = e + 1;
    }
    b.lines.resize(cnt);
    size_t p = 0, i = 0;
    while (p < n) {
        char* e = (char*)memchr(base + p, eol, n - p);
        if (eol != '\0' && memchr(base + p, '\0', e - (base + p))) b.has_nul = true;
        *e = '\0';
        Line l{base + p, (size_t)(e - (base + p)), nullptr, nullptr};
        init_line_keys(l);
        b.lines[i++] = l;
        p = (size_t)(e - base) + 1;
    }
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
    }
}

bool PipeReader::at_end() const { return fi_ >= fds_.size() && carry_.empty(); }

bool PipeReader::read_chunk(InputData& in, int P, size_t limit) {
    const char eol = g_cfg.eolchar;
    if (at_end()) return false;
    size_t block_size = g_tiny_chunks ? 64 : (size_t(16) << 20);
    if (limit != SIZE_MAX) block_size = std::max<size_t>(64, std::min(block_size, limit / 4 + 1));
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
    std::atomic<double> t_touch{0}, t_split{0};

    auto worker = [&]() {
        std::unique_lock<std::mutex> lk(mtx);
        for (;;) {
            // the reader is starving: preparing a buffer has priority
            bool starving = !reader_done && free_bufs.empty() && preparing == 0;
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
            if (!reader_done && free_bufs.size() + preparing < want_free) {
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
    auto submit = [&](std::unique_ptr<CharBuf> buf, size_t len) {
        auto blk = std::make_unique<Block>();
        blk->buf = std::move(buf);
        blk->len = len;
        Block* raw = blk.get();
        std::lock_guard<std::mutex> lk(mtx);
        blocks.push_back(std::move(blk));
        work.push_back(raw);
        ++outstanding;
        cv_work.notify_one();
    };

    while (fi_ < fds.size() && got < limit) {
        size_t fi = fi_;
        int fd = fds[fi];
        bool eof = false;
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
