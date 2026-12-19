/*******************************************************************************
 * src/parsort.cpp
 *
 * Two-phase external sort targeting 128-core / 128 GB RAM / 1 TB input.
 * Also works on 4-core / 4 GB RAM machines.
 *
 * chunk_size is derived adaptively from budget and sampled avg line length so
 * that (raw_buf + index + shadow) ≤ budget per in-flight chunk.
 * When budget allows, Phase 1 uses ping-pong: chunk k+1 fills in the
 * background while chunk k sorts, overlapping I/O and CPU.
 * Phase 2 (parallel k-way merge) pipelines the print: a printer thread
 * streams each merge segment to stdout as soon as that thread seals its
 * tmpfile, so printing overlaps with the remaining merge threads.
 *
 * Usage: parsort [--sort-algo NAME] [-S N[kKmMgG]] [--chunk-size N]
 *                [--timing] [FILE...]
 *        parsort --sort-algo list
 ******************************************************************************/

#include <iostream>
#include <vector>
#include <list>
#include <string_view>
#include <algorithm>
#include <queue>
#include <functional>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include <thread>
#include <future>
#include <atomic>
#include <cmath>
#include <locale.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/sysinfo.h>
#include <sys/sendfile.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>  // memrchr

#include <sys/resource.h>
#include <omp.h>

#include <boost/array.hpp>
#include <boost/static_assert.hpp>
#include <boost/type_traits/integral_constant.hpp>

#define PSS_CONTEST 1
#include "tools/contest.hpp"
#include "tools/stringtools.hpp"
#include "parallel/bingmann-parallel_radix_sort.hpp"
#include "sequential/inssort.hpp"
#include "sequential/bs-mkqs.hpp"
#include "sequential/bingmann-radix_sort.hpp"
#include "sequential/bingmann-mkqs.hpp"
#include "sequential/bingmann-lcp_inssort.hpp"
#include "sequential/bingmann-lcp_mergesort_binary.hpp"
#include "sequential/bingmann-lcp_mergesort_kway.hpp"
#include "rantala/tools/debug.hpp"
#include "rantala/tools/get_char.hpp"
#include "rantala/tools/median.hpp"
#include "rantala/tools/vector_malloc.hpp"
#include "rantala/tools/vector_realloc.hpp"
#include "rantala/tools/vector_block.hpp"
#include "rantala/tools/vector_bagwell.hpp"
#include "rantala/tools/vector_brodnik.hpp"
#include "rantala/tools/insertion_sort.hpp"
#include "rantala/msd_a.hpp"
#include "rantala/msd_a2.hpp"
#include "rantala/msd_ce.hpp"
#include "rantala/msd_ci.hpp"
#include "rantala/msd_dyn_block.hpp"
#include "rantala/msd_dyn_vector.hpp"

#undef debug

// ---------------------------------------------------------------------------
// Contest boilerplate (required by PSS registration macros)
// ---------------------------------------------------------------------------

Contest* getContestSingleton() {
    static Contest* c = nullptr;
    if (!c) c = new Contest;
    return c;
}
void Contest::register_contestant(Contestant* c) { m_list.push_back(c); }
void Contest::run_contest(const char*)            { std::abort(); }
bool Contest::exist_contestant(const char*)       { std::abort(); }
void Contest::list_contentants() {
    for (Contestant* c : m_list)
        std::cout << c->m_algoname << "\t" << c->m_description << "\n";
}
void Contestant_UCArray::run()          { std::abort(); }
void Contestant_UCArray::run_forked()   { std::abort(); }
void Contestant_UCArray::prepare_run()  { std::abort(); }
void Contestant_UCArray::real_run(membuffer<uint8_t*>&,
                                   std::vector<uintptr_t>&,
                                   std::vector<uint8_t>&) { std::abort(); }
void Contestant_UCArray_Parallel::run() { std::abort(); }

// ---------------------------------------------------------------------------
// Algorithm dispatch table
// ---------------------------------------------------------------------------

using SVSS = parallel_string_sorting::StringViewStringSet;

struct TextAlgo {
    const char* name;
    const char* desc;
    void (*fn)(SVSS, size_t);
};

static const TextAlgo TEXT_ALGOS[] = {
    { "insertion_sort_gen",   "Insertion sort (generic)",
      +[](SVSS ss, size_t d){ inssort::inssort_generic(ss, d); } },
    { "bingmann/msd_CE0_gen", "MSD CE0 radix sort (generic)",
      +[](SVSS ss, size_t d){ bingmann::msd_CE0_generic(ss, d); } },
    { "bingmann/msd_CI2_gen", "MSD CI2 radix sort (generic)",
      +[](SVSS ss, size_t d){ bingmann::msd_CI2_generic(ss, d); } },
    { "bingmann/mkqs_generic","Multikey quicksort (generic)",
      +[](SVSS ss, size_t d){ bingmann::mkqs_generic(ss, d); } },
    { "parallel/radix8",      "Parallel 8-bit radix sort",
      +[](SVSS ss, size_t d){ bingmann_parallel_radix_sort::parallel_radix_sort_8bit_generic(ss, d); } },
    { "parallel/radix9",      "Parallel 9-bit radix sort (default)",
      +[](SVSS ss, size_t d){ bingmann_parallel_radix_sort::parallel_radix_sort_9bit_generic(ss, d); } },
};
static constexpr size_t N_TEXT_ALGOS = sizeof(TEXT_ALGOS) / sizeof(TEXT_ALGOS[0]);

// ---------------------------------------------------------------------------
// Sort options (GNU sort compatibility)
// ---------------------------------------------------------------------------

struct SortOpts {
    bool reverse = false, unique = false;
    bool numeric = false, general_numeric = false;
    bool ignore_case = false, ignore_blanks = false;
    bool zero_terminated = false;
    bool check = false, check_quiet = false;
    bool stable = false;
    bool use_locale = false;
    const char* output = nullptr;
    char record_sep() const { return zero_terminated ? '\0' : '\n'; }
};

// true when PSS byte-comparison algorithms are usable (no locale/numeric/case)
static bool use_pss(const SortOpts& o) {
    return !o.use_locale && !o.ignore_case && !o.ignore_blanks
        && !o.numeric && !o.general_numeric;
}

// Skip leading blanks
static std::string_view skip_blanks(std::string_view sv) {
    while (!sv.empty() && isblank((unsigned char)sv[0])) sv.remove_prefix(1);
    return sv;
}

// Compare two lines (without -r). Returns <0, 0, >0.
static int line_cmp(std::string_view a, std::string_view b, const SortOpts& o) {
    if (o.ignore_blanks) { a = skip_blanks(a); b = skip_blanks(b); }
    if (o.numeric || o.general_numeric) {
        char* ea = nullptr; char* eb = nullptr;
        double va = a.empty() ? 0.0 : strtod(a.data(), &ea);
        double vb = b.empty() ? 0.0 : strtod(b.data(), &eb);
        bool na = std::isnan(va), nb = std::isnan(vb);
        // NaN sorts first (matches GNU sort -g behaviour)
        if (na && nb) return 0;
        if (na) return -1;
        if (nb) return  1;
        if (va < vb) return -1;
        if (va > vb) return  1;
        return 0;
    }
    if (o.use_locale) {
        std::string sa(a), sb(b);
        return strcoll(sa.c_str(), sb.c_str());
    }
    if (o.ignore_case) {
        size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i < n; ++i) {
            int ca = tolower((unsigned char)a[i]);
            int cb = tolower((unsigned char)b[i]);
            if (ca != cb) return ca - cb;
        }
        return (int)a.size() - (int)b.size();
    }
    int r = memcmp(a.data(), b.data(), std::min(a.size(), b.size()));
    if (r != 0) return r;
    return (int)a.size() - (int)b.size();
}

// Returns true if a < b (accounting for -r)
static bool line_less(std::string_view a, std::string_view b, const SortOpts& o) {
    int r = line_cmp(a, b, o);
    return o.reverse ? r > 0 : r < 0;
}

// ---------------------------------------------------------------------------
// Memory debugging helpers
// ---------------------------------------------------------------------------

// Read MemAvailable from /proc/meminfo; falls back to sysinfo.freeram.
static size_t get_avail_ram_bytes() {
    FILE* f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            unsigned long kb;
            if (sscanf(line, "MemAvailable: %lu kB", &kb) == 1) {
                fclose(f);
                return (size_t)kb << 10;
            }
        }
        fclose(f);
    }
    struct sysinfo si; sysinfo(&si);
    return (size_t)si.freeram * si.mem_unit;
}

static long rss_mib() {
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256]; long kb = -1;
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, "VmRSS:", 6) == 0) { sscanf(line + 6, "%ld", &kb); break; }
    fclose(f);
    return kb < 0 ? -1 : kb / 1024;
}

static long peak_rss_mib() {
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256]; long kb = -1;
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, "VmPeak:", 7) == 0) { sscanf(line + 7, "%ld", &kb); break; }
    fclose(f);
    return kb < 0 ? -1 : kb / 1024;
}

static void mem_report(const char* label) {
    fprintf(stderr, "  MEM %-32s  rss=%4ld MiB  peak=%4ld MiB\n",
            label, rss_mib(), peak_rss_mib());
}

// ---------------------------------------------------------------------------
// Size helpers
// ---------------------------------------------------------------------------

static size_t parse_size(const char* s) {
    char* end;
    unsigned long long v = strtoull(s, &end, 10);
    switch (*end) {
        case 'k': case 'K': v <<= 10; break;
        case 'm': case 'M': v <<= 20; break;
        case 'g': case 'G': v <<= 30; break;
        case 't': case 'T': v <<= 40; break;
        default: break;
    }
    return static_cast<size_t>(v);
}

// Sample avg line length from up to 3 positions in the first input file
// (beginning, middle, end).  Returns bytes per line (excl. \n), min 4.
// Defaults to 20 for stdin.
static size_t sample_avg_line_len(const std::vector<const char*>& files) {
    char sample[65536];
    for (const char* path : files) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        struct stat st; fstat(fd, &st);
        size_t fsz = (size_t)st.st_size;
        size_t total_nl = 0, total_bytes = 0;
        size_t positions[] = {
            0,
            fsz / 2,
            fsz > sizeof(sample) ? fsz - sizeof(sample) : 0,
        };
        for (size_t pos : positions) {
            ssize_t nr = pread(fd, sample, sizeof(sample), (off_t)pos);
            if (nr <= 0) continue;
            for (ssize_t i = 0; i < nr; ++i)
                if (sample[i] == '\n') ++total_nl;
            total_bytes += (size_t)nr;
        }
        close(fd);
        if (total_nl == 0) return 20;
        return std::max(total_bytes / total_nl, size_t(4));
    }
    return 20;  // stdin or all files empty
}

// Compute chunk_size from budget and pipeline parameters.
//
// budget = -S value (if given) or 100 MiB * n_workers (shared-machine default).
// Pipeline: 1 reader + READ_DEPTH=2 readq + N sort + WRITE_DEPTH=2 writeq + N_WRITERS=2
//   → N_BUFS = N + 7 raw buffers, each chunk_size bytes.
// Additional views overhead: each of N sort workers builds string_views before packing.
//   peak_views_per_worker = chunk_size * 16 / L  (16 = sizeof string_view)
// Total peak = chunk_size * (N_BUFS + N * 16/L)
// Solving: chunk_size = budget * L / (N_BUFS * L + N * 16)
// Minimum chunk_size = 4 MiB (degenerate-case guard).
static size_t compute_chunk_size(size_t budget_forced, int n_workers, size_t avg_line_len) {
    size_t N      = (size_t)n_workers;
    size_t budget = budget_forced ? budget_forced : (size_t(100) << 20) * N;
    size_t L      = std::max(avg_line_len, size_t(1));
    size_t N_BUFS = N + 7;
    size_t denom  = N_BUFS * L + N * 16;
    size_t cs     = denom > 0 ? budget * L / denom : (64u << 20);
    return std::max(cs, size_t(4u << 20));
}

// ---------------------------------------------------------------------------
// TmpFile: RAII wrapper around a mkstemp file
// ---------------------------------------------------------------------------

struct TmpFile {
    int    fd          = -1;
    char   path[256]   = {};
    size_t size        = 0;
    size_t data_offset = 0;  // byte offset where sorted data begins (after sample header)

    TmpFile() {
        snprintf(path, sizeof(path), "/tmp/parsort_XXXXXX");
        fd = mkstemp(path);
        if (fd < 0) { perror("parsort: mkstemp"); exit(1); }
    }
    ~TmpFile() {
        if (fd >= 0)  { close(fd); fd = -1; }
        if (path[0])  { unlink(path); path[0] = 0; }
    }
    TmpFile(const TmpFile&)            = delete;
    TmpFile& operator=(const TmpFile&) = delete;
    TmpFile(TmpFile&& o) noexcept : fd(o.fd), size(o.size),
                                    data_offset(o.data_offset) {
        memcpy(path, o.path, sizeof(path));
        o.fd = -1; o.size = 0; o.path[0] = 0; o.data_offset = 0;
    }

    void seal() {
        struct stat st;
        fstat(fd, &st);
        size = static_cast<size_t>(st.st_size);
    }
};

// ---------------------------------------------------------------------------
// Binary search in a sorted chunk tmpfile (no mmap needed).
// Returns byte offset of the first line >= key, or file_size if none.
// ---------------------------------------------------------------------------

static size_t find_offset_ge(int fd, size_t data_start, size_t file_size,
                              std::string_view key, const SortOpts& opts) {
    if (key.empty() || file_size == 0) return data_start;
    char tmp[8192];
    size_t lo = data_start, hi = file_size;
    // Binary search assumes file is sorted ascending (reverse=false), so use opts_asc.
    SortOpts opts_asc = opts; opts_asc.reverse = false;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        size_t read_from = (mid >= 4096) ? mid - 4096 : 0;
        ssize_t nr = pread(fd, tmp, sizeof(tmp), read_from);
        if (nr <= 0) { hi = mid; continue; }
        size_t adj = mid - read_from;
        const char* prev_nl = (const char*)memrchr(tmp, '\n', adj);
        const char* ls = prev_nl ? prev_nl + 1 : tmp;
        const char* nl = (const char*)memchr(ls, '\n', tmp + nr - ls);
        if (!nl) { hi = (ls == tmp) ? 0 : read_from + (ls - tmp); continue; }
        std::string_view line(ls, nl - ls);
        size_t line_pos = read_from + (ls - tmp);
        if (line_cmp(line, key, opts_asc) < 0) lo = read_from + (nl - tmp) + 1;
        else                                    hi = line_pos;
    }
    return lo;
}

// ---------------------------------------------------------------------------
// ChunkStream: buffered sequential reader over a byte range of a chunk file.
// ---------------------------------------------------------------------------

struct ChunkStream {
    int    fd        = -1;
    size_t range_end = 0;
    size_t rpos      = 0;
    std::vector<char> ibuf;
    size_t boff = 0;
    size_t bend = 0;
    bool   eof_ = true;

    void open(int fd_, size_t start_off, size_t end_off, size_t bufsz) {
        fd = fd_; range_end = end_off; rpos = start_off;
        ibuf.assign(bufsz, 0);
        boff = bend = 0;
        eof_ = (start_off >= end_off);
        if (!eof_) fill();
    }

    bool eof() const { return eof_; }

    bool read_line(std::string& out) {
        if (eof_) return false;
        out.clear();
        for (;;) {
            char* p = (char*)memchr(ibuf.data() + boff, '\n', bend - boff);
            if (p) {
                out.append(ibuf.data() + boff, p - (ibuf.data() + boff));
                boff = (p - ibuf.data()) + 1;
                return true;
            }
            out.append(ibuf.data() + boff, bend - boff);
            boff = bend = 0;
            fill();
            if (bend == 0) { eof_ = true; return !out.empty(); }
        }
    }

private:
    void fill() {
        if (rpos >= range_end) return;
        size_t want = std::min(ibuf.size(), range_end - rpos);
        ssize_t nr = pread(fd, ibuf.data(), want, rpos);
        if (nr <= 0) return;
        rpos += (size_t)nr; boff = 0; bend = (size_t)nr;
    }
};

// ---------------------------------------------------------------------------
// check_sorted: verify input is already sorted; used by -c/-C
// ---------------------------------------------------------------------------

static bool check_sorted(const std::vector<const char*>& files, const SortOpts& opts) {
    char rsep = opts.record_sep();
    std::string prev, cur;
    bool first = true;
    size_t lineno = 0;

    auto check_line = [&](std::string_view line, const char* src) -> bool {
        ++lineno;
        if (!first && line_less(line, prev, opts)) {
            if (!opts.check_quiet)
                fprintf(stderr, "parsort: %s:%zu: disorder: %.*s\n",
                        src, lineno, (int)line.size(), line.data());
            return false;
        }
        first = false;
        prev.assign(line);
        return true;
    };

    auto process_fd = [&](int fd, const char* name) -> bool {
        std::vector<char> buf(4u << 20);
        std::string acc;
        ssize_t nr;
        while ((nr = read(fd, buf.data(), buf.size())) > 0) {
            for (ssize_t i = 0; i < nr; ++i) {
                if (buf[i] == rsep) {
                    if (!check_line(acc, name)) return false;
                    acc.clear();
                } else {
                    acc += buf[i];
                }
            }
        }
        if (!acc.empty() && !check_line(acc, name)) return false;
        return true;
    };

    if (files.empty()) return process_fd(STDIN_FILENO, "stdin");
    for (const char* path : files) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) { perror(path); return false; }
        bool r = process_fd(fd, path);
        close(fd);
        if (!r) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// reverse_cat: read fd (ascending lines) backwards, write lines in reverse
// ---------------------------------------------------------------------------

// fd_start: byte offset in fd where data begins; data_size: bytes of data
static void reverse_cat(int fd, size_t fd_start, size_t data_size, int out_fd, char rsep) {
    if (data_size == 0) return;
    size_t abs_end = fd_start + data_size;
    // Skip trailing separator if present
    { char c; if (pread(fd, &c, 1, abs_end-1) == 1 && c == rsep) abs_end--; }
    if (abs_end <= fd_start) return;

    const size_t RBUF = 1u << 20;
    std::vector<char> rbuf(RBUF);
    std::string pending;  // leftward fragment of current line being assembled

    size_t pos = abs_end;
    while (pos > fd_start) {
        size_t want = std::min(RBUF, pos - fd_start);
        pos -= want;
        ssize_t got = pread(fd, rbuf.data(), want, (off_t)pos);
        if (got <= 0) break;

        size_t end = (size_t)got;
        while (end > 0) {
            const char* sep = (const char*)memrchr(rbuf.data(), rsep, end);
            if (sep) {
                size_t llen = end - (size_t)(sep + 1 - rbuf.data());
                write(out_fd, sep + 1, llen);
                if (!pending.empty()) { write(out_fd, pending.data(), pending.size()); pending.clear(); }
                write(out_fd, &rsep, 1);
                end = (size_t)(sep - rbuf.data());
            } else {
                pending = std::string(rbuf.data(), end) + pending;
                end = 0;
            }
        }
    }
    if (!pending.empty()) {
        write(out_fd, pending.data(), pending.size());
        write(out_fd, &rsep, 1);
    }
}

// ---------------------------------------------------------------------------
// Phase 1: sort input in fixed-size chunks → sorted tmpfiles
//
// Pipeline: reader thread → read_queue (depth N) → N sort workers (sequential)
//         → write_queue (depth N) → N writer threads
// Buffer pool: 1 (reader) + N (rq) + N (sorting) + N (wq) + N (writing)
// ---------------------------------------------------------------------------

static std::vector<TmpFile> sort_all_chunks(
    const std::vector<const char*>& files,
    size_t chunk_size,
    const TextAlgo* talgo,
    bool timing,
    int n_workers,
    const SortOpts& opts)
{
    const size_t N           = (size_t)n_workers;
    const size_t READ_DEPTH  = 2;
    const size_t WRITE_DEPTH = 2;
    const size_t N_WRITERS   = 2;
    const size_t BUF_SZ      = chunk_size + (1u << 20);
    const size_t N_BUFS      = 1 + READ_DEPTH + N + WRITE_DEPTH + N_WRITERS;

    // Pre-allocate all raw buffers
    std::vector<std::vector<char>> buf_storage(N_BUFS);
    for (auto& b : buf_storage) b.resize(BUF_SZ);

    // Free-buffer pool
    std::mutex              free_mtx;
    std::condition_variable free_cv;
    std::queue<std::vector<char>*> free_pool;
    for (auto& b : buf_storage) free_pool.push(&b);

    auto acquire_buf = [&]() -> std::vector<char>* {
        std::unique_lock<std::mutex> lk(free_mtx);
        free_cv.wait(lk, [&]{ return !free_pool.empty(); });
        auto* p = free_pool.front(); free_pool.pop();
        return p;
    };
    auto release_buf = [&](std::vector<char>* p) {
        { std::unique_lock<std::mutex> lk(free_mtx); free_pool.push(p); }
        free_cv.notify_one();
    };

    // Read queue: filled buffers waiting for a sort worker
    struct ReadJob { std::vector<char>* buf; size_t scan_end; bool is_last; };
    std::mutex              rq_mtx;
    std::condition_variable rq_cv;
    std::queue<ReadJob>     rq;
    bool                    rq_done = false;

    auto enqueue_read = [&](ReadJob job) {
        std::unique_lock<std::mutex> lk(rq_mtx);
        rq_cv.wait(lk, [&]{ return rq.size() < READ_DEPTH; });
        rq.push(std::move(job));
        rq_cv.notify_all();
    };

    // Write queue: packed sorted data in buf, waiting for a writer thread
    struct WriteJob {
        std::vector<char>*       buf;
        size_t                   packed_size;
        std::vector<std::string> samples;
    };
    std::mutex              wq_mtx;
    std::condition_variable wq_cv;
    std::queue<WriteJob>    wq;
    bool                    wq_done = false;

    auto enqueue_write = [&](std::vector<char>* buf,
                             size_t packed_size,
                             std::vector<std::string> samples) -> double {
        double t0 = omp_get_wtime();
        std::unique_lock<std::mutex> lk(wq_mtx);
        wq_cv.wait(lk, [&]{ return wq.size() < WRITE_DEPTH; });
        double waited = omp_get_wtime() - t0;
        wq.push({buf, packed_size, std::move(samples)});
        wq_cv.notify_all();
        return waited;
    };

    // Result list and aggregate timing
    std::vector<TmpFile> result;
    std::mutex           result_mtx;
    double total_sort_time  = 0.0;
    double total_write_time = 0.0;
    std::mutex           timing_mtx;
    std::atomic<int>     chunk_counter{0};
    std::atomic<bool>    monitor_stop{false};

    // Writer thread body: drain write queue → flush packed buf directly to a tmpfile
    auto writer_body = [&]() {
        for (;;) {
            WriteJob job;
            {
                std::unique_lock<std::mutex> lk(wq_mtx);
                wq_cv.wait(lk, [&]{ return !wq.empty() || wq_done; });
                if (wq.empty()) break;
                job = std::move(wq.front()); wq.pop();
                wq_cv.notify_all();
            }
            double tw = timing ? omp_get_wtime() : 0;
            TmpFile tmp;

            // Build sample header: each sample line followed by '\n'.
            std::string hdr;
            for (const auto& s : job.samples) { hdr += s; hdr += '\n'; }
            job.samples.clear(); job.samples.shrink_to_fit();

            // Write: 4-byte uint32_t header length, then header, then sorted data.
            uint32_t hdr_len = (uint32_t)hdr.size();
            auto write_all = [&](const void* p, size_t n) {
                const char* cp = (const char*)p;
                while (n > 0) {
                    ssize_t nw = write(tmp.fd, cp, n);
                    if (nw <= 0) { perror("parsort: write chunk"); exit(1); }
                    cp += nw; n -= nw;
                }
            };
            write_all(&hdr_len, sizeof(hdr_len));
            write_all(hdr.data(), hdr.size());
            hdr.clear(); hdr.shrink_to_fit();
            tmp.data_offset = sizeof(hdr_len) + hdr_len;
            write_all(job.buf->data(), job.packed_size);
            tmp.seal();
            if (timing) {
                std::lock_guard<std::mutex> lk(timing_mtx);
                total_write_time += omp_get_wtime() - tw;
            }
            release_buf(job.buf);
            {
                std::lock_guard<std::mutex> lk(result_mtx);
                result.push_back(std::move(tmp));
            }
        }
    };

    std::vector<std::thread> writers;
    writers.reserve(N_WRITERS);
    for (size_t w = 0; w < N_WRITERS; ++w)
        writers.emplace_back(writer_body);

    // Sort worker body: dequeue → build views → sort (single-threaded) → enqueue write
    auto sort_worker_body = [&]() {
        omp_set_num_threads(1);  // prevent OMP expansion: each worker sorts alone
        for (;;) {
            ReadJob job;
            double tw_wait_r = 0;
            {
                double t0 = timing ? omp_get_wtime() : 0;
                std::unique_lock<std::mutex> lk(rq_mtx);
                rq_cv.wait(lk, [&]{ return !rq.empty() || rq_done; });
                if (rq.empty()) break;
                job = std::move(rq.front()); rq.pop();
                rq_cv.notify_all();
                if (timing) tw_wait_r = omp_get_wtime() - t0;
            }

            const char* pbuf     = job.buf->data();
            size_t      scan_end = job.scan_end;

            std::vector<std::string_view> views;
            {
                size_t ls = 0; const char* p;
                while ((p = (const char*)memchr(pbuf + ls, '\n', scan_end - ls))) {
                    views.emplace_back(pbuf + ls, p - (pbuf + ls));
                    ls = p + 1 - pbuf;
                }
                if (job.is_last && ls < scan_end)
                    views.emplace_back(pbuf + ls, scan_end - ls);
            }

            double tw_sort = 0, tw_wait_w = 0;
            if (!views.empty()) {
                double ts = timing ? omp_get_wtime() : 0;
                // For chunk path, always sort ascending (reverse applied at final output).
                // Use PSS algorithm if no custom comparator needed; else std::sort/stable_sort.
                SortOpts opts_asc = opts; opts_asc.reverse = false;
                if (use_pss(opts)) {
                    SVSS ss(views.data(), views.data() + views.size());
                    talgo->fn(ss, 0);
                } else if (opts.stable) {
                    std::stable_sort(views.begin(), views.end(),
                        [&opts_asc](std::string_view a, std::string_view b){
                            return line_less(a, b, opts_asc);
                        });
                } else {
                    std::sort(views.begin(), views.end(),
                        [&opts_asc](std::string_view a, std::string_view b){
                            return line_less(a, b, opts_asc);
                        });
                }
                tw_sort = timing ? omp_get_wtime() - ts : 0;

                // Sample 1000 evenly-spaced lines from sorted views for Phase 2a splitter computation.
                std::vector<std::string> chunk_samples;
                const int N_SAMPLES = 1000;
                int nv = (int)views.size();
                int nt = std::min(N_SAMPLES, nv);
                chunk_samples.reserve(nt);
                for (int i = 0; i < nt; ++i)
                    chunk_samples.emplace_back(views[(size_t)i * nv / nt]);

                // Pack sorted lines back into buf in order, then free views.
                // views point into buf but packing order may differ from storage order,
                // so we use a temporary buffer to avoid clobbering unread source data.
                std::vector<char> packed;
                packed.reserve(scan_end + 1);
                for (const auto& sv : views) {
                    packed.insert(packed.end(), sv.data(), sv.data() + sv.size());
                    packed.push_back('\n');
                }
                views.clear(); views.shrink_to_fit();
                size_t packed_size = packed.size();
                memcpy(job.buf->data(), packed.data(), packed_size);
                packed.clear(); packed.shrink_to_fit();

                tw_wait_w = enqueue_write(job.buf, packed_size,
                                          std::move(chunk_samples));
            } else {
                release_buf(job.buf);
            }

            int ci = chunk_counter.fetch_add(1);
            if (timing) {
                std::lock_guard<std::mutex> lk(timing_mtx);
                total_sort_time += tw_sort;
                fprintf(stderr,
                    "  chunk[%3d]  data=%3zu MiB  wait_r=%6.3f  sort=%6.3f  wait_w=%6.3f\n",
                    ci, scan_end >> 20, tw_wait_r, tw_sort, tw_wait_w);
            }
        }
    };

    // Queue-depth monitor: every 500 ms (only under --timing)
    double monitor_t0 = omp_get_wtime();
    std::thread monitor_thread;
    if (timing) {
        monitor_thread = std::thread([&]() {
            while (!monitor_stop.load(std::memory_order_relaxed)) {
                usleep(500000);
                if (monitor_stop.load(std::memory_order_relaxed)) break;
                size_t rqs, wqs, fps;
                { std::lock_guard<std::mutex> lk(rq_mtx);   rqs = rq.size(); }
                { std::lock_guard<std::mutex> lk(wq_mtx);   wqs = wq.size(); }
                { std::lock_guard<std::mutex> lk(free_mtx); fps = free_pool.size(); }
                fprintf(stderr, "  qmon  t=%6.1f  rq=%zu/%zu  wq=%zu/%zu  free=%zu/%zu\n",
                        omp_get_wtime() - monitor_t0, rqs, READ_DEPTH, wqs, WRITE_DEPTH, fps, N_BUFS);
            }
        });
    }

    std::vector<std::thread> sort_workers;
    sort_workers.reserve(N);
    for (size_t w = 0; w < N; ++w)
        sort_workers.emplace_back(sort_worker_body);

    // ── Reader thread: fills buffers and enqueues ReadJobs ──────────────────
    std::thread reader_thread([&]() {
        const size_t READ_UNIT = 4u << 20;
        bool   use_stdin = files.empty();
        size_t fi = 0, foff = 0;
        int    cur_fd = -1;
        std::vector<char> carry;

        for (;;) {
            auto* buf = acquire_buf();
            char* dst = buf->data();

            size_t clen = carry.size();
            if (clen) memcpy(dst, carry.data(), clen);
            carry.clear();

            size_t pos = 0, want = chunk_size - clen;
            bool   eof = false;

            while (pos < want) {
                if (use_stdin) {
                    if (fi > 0) { eof = true; break; }
                    ssize_t nr = read(STDIN_FILENO, dst + clen + pos,
                                      std::min(want - pos, READ_UNIT));
                    if (nr <= 0) { fi = 1; eof = true; break; }
                    pos += (size_t)nr;
                } else {
                    if (fi >= files.size()) { eof = true; break; }
                    if (cur_fd < 0) {
                        cur_fd = open(files[fi], O_RDONLY);
                        if (cur_fd < 0) {
                            fprintf(stderr, "parsort: %s: %s\n",
                                    files[fi], strerror(errno));
                            exit(1);
                        }
                        foff = 0;
                    }
                    ssize_t nr = pread(cur_fd, dst + clen + pos,
                                       std::min(want - pos, READ_UNIT), foff);
                    if (nr <= 0) {
                        close(cur_fd); cur_fd = -1; ++fi; foff = 0;
                        continue;
                    }
                    foff += (size_t)nr; pos += (size_t)nr;
                }
            }

            size_t used = clen + pos;
            if (used == 0) { release_buf(buf); break; }

            const char* last_nl = eof
                ? nullptr : (const char*)memrchr(dst, '\n', used);
            size_t scan_end = last_nl
                ? (size_t)(last_nl + 1 - dst)
                : (eof ? used : 0);
            if (scan_end == 0 && !eof) scan_end = used;  // line > chunk_size

            size_t carry_len = eof ? 0 : used - scan_end;
            if (carry_len > 0)
                carry.assign(dst + scan_end, dst + used);

            enqueue_read({buf, scan_end, eof});
            if (eof) break;
        }

        if (cur_fd >= 0) { close(cur_fd); cur_fd = -1; }
        { std::unique_lock<std::mutex> lk(rq_mtx); rq_done = true; }
        rq_cv.notify_all();
    });

    if (timing) mem_report("after buf alloc");

    reader_thread.join();
    for (auto& w : sort_workers) w.join();

    if (timing && monitor_thread.joinable()) {
        monitor_stop = true;
        monitor_thread.join();
    }

    { std::unique_lock<std::mutex> lk(wq_mtx); wq_done = true; }
    wq_cv.notify_all();
    for (auto& w : writers) w.join();

    if (timing)
        fprintf(stderr, "chunks=%zu  chunk_sort=%.3f(sum,%d-workers)  chunk_write=%.3f(sum,%d-writers)\n",
                result.size(), total_sort_time, n_workers, total_write_time, (int)N_WRITERS);
    return result;
}

// ---------------------------------------------------------------------------
// Phase 2a: sample splitters from sorted chunk files
// ---------------------------------------------------------------------------

static std::vector<std::string> compute_splitters(
    const std::vector<TmpFile>& chunks, int n_threads, const SortOpts& opts)
{
    if (n_threads <= 1 || chunks.empty()) return {};

    std::vector<std::string> all_samples;
    for (const auto& c : chunks) {
        if (c.data_offset < sizeof(uint32_t)) continue;
        uint32_t hdr_len;
        if (pread(c.fd, &hdr_len, sizeof(hdr_len), 0) != sizeof(hdr_len)) continue;
        if (hdr_len == 0) continue;
        std::string hdr(hdr_len, '\0');
        if ((size_t)pread(c.fd, hdr.data(), hdr_len, sizeof(hdr_len)) != hdr_len) continue;
        for (size_t pos = 0; pos < hdr.size(); ) {
            size_t nl = hdr.find('\n', pos);
            if (nl == std::string::npos) break;
            all_samples.emplace_back(hdr, pos, nl - pos);
            pos = nl + 1;
        }
    }

    SortOpts opts_asc = opts; opts_asc.reverse = false;
    std::sort(all_samples.begin(), all_samples.end(),
        [&opts_asc](const std::string& a, const std::string& b){
            return line_cmp(a, b, opts_asc) < 0;
        });
    all_samples.erase(std::unique(all_samples.begin(), all_samples.end(),
        [&opts_asc](const std::string& a, const std::string& b){
            return line_cmp(a, b, opts_asc) == 0;
        }), all_samples.end());

    std::vector<std::string> splitters;
    int n = (int)all_samples.size();
    for (int i = 1; i < n_threads && i * n / n_threads < n; ++i)
        splitters.push_back(all_samples[(size_t)i * n / n_threads]);
    splitters.erase(std::unique(splitters.begin(), splitters.end(),
        [&opts_asc](const std::string& a, const std::string& b){
            return line_cmp(a, b, opts_asc) == 0;
        }), splitters.end());
    return splitters;
}

// ---------------------------------------------------------------------------
// In-order merge output queue with backpressure.
//
// n_workers threads each grab one block task at a time (atomic counter),
// merge their key range into one malloc'd buffer, and call complete(i, b).
// The printer calls next() which returns blocks in order, sleeping when
// the next block isn't ready yet. Backpressure via max_inflight limits
// total in-flight memory to max_inflight * BLOCK_SIZE.
// ---------------------------------------------------------------------------

struct MergeBlock { char* data; size_t size; };

struct MergeOutputQueue {
    static constexpr size_t BLOCK_SIZE = 64u << 20;  // 64 MiB target

    int                      n_blocks;
    int                      max_inflight;
    std::mutex               mtx;
    std::condition_variable  cv_printer;
    std::condition_variable  cv_worker;
    std::vector<MergeBlock>  blocks;
    std::vector<bool>        ready;
    int                      n_inflight = 0;
    int                      head       = 0;

    MergeOutputQueue(int n, int max_inf)
        : n_blocks(n), max_inflight(max_inf),
          blocks(n, MergeBlock{nullptr, 0}), ready(n, false) {}

    void acquire_slot() {
        std::unique_lock<std::mutex> lk(mtx);
        cv_worker.wait(lk, [&]{ return n_inflight < max_inflight; });
        ++n_inflight;
    }

    void complete(int i, MergeBlock b) {
        { std::lock_guard<std::mutex> lk(mtx); blocks[i] = b; ready[i] = true; }
        cv_printer.notify_all();
    }

    // Returns {nullptr,0} after all blocks have been consumed.
    MergeBlock next() {
        std::unique_lock<std::mutex> lk(mtx);
        if (head >= n_blocks) return {nullptr, 0};
        cv_printer.wait(lk, [&]{ return ready[head]; });
        MergeBlock b = blocks[head];
        ready[head] = false; blocks[head] = {};
        ++head; --n_inflight;
        cv_worker.notify_one();
        return b;
    }
};

// ---------------------------------------------------------------------------
// Phase 2b: parallel k-way merge (work-stealing, streaming to stdout)
//
// n_workers threads compete for n_blocks merge tasks via an atomic counter.
// Each task merges one ~64 MiB key-range slice from all sorted chunks into
// a single malloc'd block. Blocks are delivered to MergeOutputQueue in order.
// ---------------------------------------------------------------------------

static void parallel_merge(
    const std::vector<TmpFile>& chunks,
    const std::vector<std::string>& splitters,
    int n_workers,
    size_t chunk_size,
    bool timing,
    MergeOutputQueue& moq,
    const SortOpts& opts)
{
    int    n_blocks  = (int)splitters.size() + 1;
    size_t n_chunks  = chunks.size();
    // Stream buffer: sized for n_workers concurrent merges, each reading all chunks
    size_t concurrent_streams = (size_t)n_workers * n_chunks;
    size_t stream_bufsz = concurrent_streams > 0 ? chunk_size / concurrent_streams : (64u << 10);
    stream_bufsz = std::max(stream_bufsz, size_t(64u << 10));
    stream_bufsz = std::min(stream_bufsz, size_t(4u  << 20));

    double t0 = timing ? omp_get_wtime() : 0;
    std::atomic<int> next_block{0};

    auto worker = [&]() {
        for (;;) {
            int i = next_block.fetch_add(1);
            if (i >= n_blocks) break;

            moq.acquire_slot();

            std::string_view lo_sv = (i == 0)
                ? std::string_view{}
                : std::string_view(splitters[i - 1]);
            std::string_view hi_sv = (i < (int)splitters.size())
                ? std::string_view(splitters[i])
                : std::string_view{};

            // Chunk files are always sorted ascending (reverse handled at output).
            SortOpts opts_asc = opts; opts_asc.reverse = false;

            std::vector<ChunkStream> streams(n_chunks);
            for (size_t ci = 0; ci < n_chunks; ++ci) {
                size_t doff  = chunks[ci].data_offset;
                size_t start = lo_sv.empty() ? doff
                    : find_offset_ge(chunks[ci].fd, doff, chunks[ci].size, lo_sv, opts_asc);
                size_t end   = hi_sv.empty() ? chunks[ci].size
                    : find_offset_ge(chunks[ci].fd, doff, chunks[ci].size, hi_sv, opts_asc);
                if (start < end)
                    streams[ci].open(chunks[ci].fd, start, end, stream_bufsz);
            }

            struct Entry {
                std::string line;
                size_t      si;
            };
            // min-heap: smallest line at top (ascending merge; reverse applied at output)
            auto heap_cmp = [&opts_asc](const Entry& a, const Entry& b) -> bool {
                // returns true if a > b (a should come after b = lower priority)
                return line_less(b.line, a.line, opts_asc);
            };
            std::priority_queue<Entry, std::vector<Entry>, decltype(heap_cmp)> heap(heap_cmp);
            for (size_t ci = 0; ci < n_chunks; ++ci) {
                std::string s;
                if (streams[ci].read_line(s))
                    heap.push({std::move(s), ci});
            }

            size_t capacity = MergeOutputQueue::BLOCK_SIZE + (1u << 20);
            char*  buf      = (char*)malloc(capacity);
            size_t pos      = 0;

            std::string prev_line;
            bool first_entry = true;
            while (!heap.empty()) {
                Entry e = std::move(const_cast<Entry&>(heap.top()));
                heap.pop();
                // Apply -u (unique): skip lines equal to previous
                if (opts.unique && !first_entry &&
                    line_cmp(e.line, prev_line, opts_asc) == 0) {
                    // skip duplicate
                } else {
                    size_t needed = e.line.size() + 1;
                    if (pos + needed > capacity) {
                        capacity = std::max(capacity * 2, pos + needed);
                        buf = (char*)realloc(buf, capacity);
                    }
                    memcpy(buf + pos, e.line.data(), e.line.size());
                    buf[pos + e.line.size()] = '\n';
                    pos += needed;
                    prev_line = e.line;
                    first_entry = false;
                }

                std::string next;
                if (streams[e.si].read_line(next))
                    heap.push({std::move(next), e.si});
            }

            moq.complete(i, {buf, pos});
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(n_workers);
    for (int w = 0; w < n_workers; ++w) workers.emplace_back(worker);
    for (auto& w : workers) w.join();

    if (timing)
        fprintf(stderr, "merge=%.3f(%d-workers)  stream_buf=%zu KiB\n",
                omp_get_wtime() - t0, n_workers, stream_bufsz >> 10);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char* argv[]) {
    const char* algo_name   = nullptr;
    size_t      budget_forced = 0;
    bool        timing      = false;
    int         n_workers   = -1;  // -1 = use omp_get_max_threads()
    std::vector<const char*> files;
    SortOpts opts;

    // Locale detection
    setlocale(LC_ALL, "");
    {
        const char* lc = setlocale(LC_COLLATE, nullptr);
        opts.use_locale = lc && strcmp(lc, "C") != 0 && strcmp(lc, "POSIX") != 0;
    }

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strcmp(a, "--sort-algo") == 0 && i+1 < argc) {
            algo_name = argv[++i];
        } else if ((strcmp(a, "--chunk-size") == 0 || strcmp(a, "-S") == 0) && i+1 < argc) {
            budget_forced = parse_size(argv[++i]);
        } else if (strcmp(a, "--workers") == 0 && i+1 < argc) {
            n_workers = std::max(1, atoi(argv[++i]));
        } else if (strcmp(a, "--timing") == 0) {
            timing = true;
        } else if (strcmp(a, "-r") == 0 || strcmp(a, "--reverse") == 0) {
            opts.reverse = true;
        } else if (strcmp(a, "-u") == 0 || strcmp(a, "--unique") == 0) {
            opts.unique = true;
        } else if (strcmp(a, "-n") == 0 || strcmp(a, "--numeric-sort") == 0) {
            opts.numeric = true;
        } else if (strcmp(a, "-g") == 0 || strcmp(a, "--general-numeric-sort") == 0) {
            opts.general_numeric = true;
        } else if (strcmp(a, "-f") == 0 || strcmp(a, "--ignore-case") == 0) {
            opts.ignore_case = true;
        } else if (strcmp(a, "-b") == 0 || strcmp(a, "--ignore-leading-blanks") == 0) {
            opts.ignore_blanks = true;
        } else if (strcmp(a, "-z") == 0 || strcmp(a, "--zero-terminated") == 0) {
            opts.zero_terminated = true;
        } else if (strcmp(a, "-s") == 0 || strcmp(a, "--stable") == 0) {
            opts.stable = true;
        } else if (strcmp(a, "-c") == 0 || strcmp(a, "--check") == 0) {
            opts.check = true;
        } else if (strcmp(a, "-C") == 0) {
            opts.check = true; opts.check_quiet = true;
        } else if (strncmp(a, "--check=", 8) == 0) {
            opts.check = true;
            if (strcmp(a+8, "quiet") == 0 || strcmp(a+8, "silent") == 0)
                opts.check_quiet = true;
        } else if ((strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0) && i+1 < argc) {
            opts.output = argv[++i];
        } else if (strncmp(a, "--output=", 9) == 0) {
            opts.output = a+9;
        } else if ((strcmp(a, "-k") == 0 || strcmp(a, "--key") == 0) && i+1 < argc) {
            ++i; fprintf(stderr, "parsort: warning: -k not yet supported, ignored\n");
        } else if ((strcmp(a, "-t") == 0 || strcmp(a, "--field-separator") == 0) && i+1 < argc) {
            ++i; fprintf(stderr, "parsort: warning: -t not yet supported, ignored\n");
        } else if (a[0] == '-' && a[1] != '-' && a[1] != '\0' && a[2] != '\0') {
            // Combined single-letter flags like -rn, -ru
            for (int j = 1; a[j]; ++j) {
                switch (a[j]) {
                    case 'r': opts.reverse = true; break;
                    case 'u': opts.unique = true; break;
                    case 'n': opts.numeric = true; break;
                    case 'g': opts.general_numeric = true; break;
                    case 'f': opts.ignore_case = true; break;
                    case 'b': opts.ignore_blanks = true; break;
                    case 'z': opts.zero_terminated = true; break;
                    case 's': opts.stable = true; break;
                    case 'c': opts.check = true; break;
                    default: break; // ignore unknown combined flags
                }
            }
        } else if (a[0] != '-' || strcmp(a, "-") == 0) {
            files.push_back(a);
        }
        // ignore unknown long flags silently for forward compat with GNU sort invocations
    }

    // -c / -C: check mode
    if (opts.check) {
        bool sorted = check_sorted(files, opts);
        return sorted ? 0 : 1;
    }

    if (algo_name && strcmp(algo_name, "list") == 0) {
        for (const auto& a : TEXT_ALGOS)
            printf("%s\t%s\n", a.name, a.desc);
        return 0;
    }

    const TextAlgo* talgo = nullptr;
    if (algo_name) {
        for (const auto& a : TEXT_ALGOS)
            if (strcmp(a.name, algo_name) == 0) { talgo = &a; break; }
        if (!talgo) {
            fprintf(stderr, "parsort: unknown algorithm '%s'. "
                    "Use --sort-algo list.\n", algo_name);
            return 1;
        }
    } else {
        talgo = &TEXT_ALGOS[N_TEXT_ALGOS - 1]; // parallel/radix9
    }

    int n_threads_avail = omp_get_max_threads();
    if (n_workers < 0) n_workers = n_threads_avail;

    // Sample avg line length to derive chunk_size
    size_t avg_line_len = sample_avg_line_len(files);
    size_t chunk_size   = compute_chunk_size(budget_forced, n_workers, avg_line_len);

    // Open output fd
    int out_fd = STDOUT_FILENO;
    if (opts.output) {
        out_fd = open(opts.output, O_WRONLY|O_CREAT|O_TRUNC, 0666);
        if (out_fd < 0) { perror(opts.output); return 1; }
    }

    // Determine if fast path is possible:
    // all inputs are regular files AND total fits in chunk_size OR in free RAM.
    bool   can_fast_path = !files.empty();
    size_t total_size    = 0;
    if (can_fast_path) {
        for (const char* path : files) {
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
                can_fast_path = false; break;
            }
            total_size += static_cast<size_t>(st.st_size);
        }
    }
    bool use_fast_path = can_fast_path && (total_size <= chunk_size);
    if (can_fast_path && !use_fast_path) {
        // Also use fast path when total fits in available RAM.
        // Peak = total_size + 3 * views_bytes + 256 MiB
        //      = total_size * (1 + 48/L) + 256 MiB
        size_t L = std::max(avg_line_len, size_t(4));
        size_t fast_peak = total_size + total_size * 48 / L + (256u << 20);
        size_t free_ram = get_avail_ram_bytes();
        if (fast_peak <= free_ram * 9 / 10)
            use_fast_path = true;
    }

    double t0 = omp_get_wtime();

    // ── Fast path ──────────────────────────────────────────────────────────
    if (use_fast_path) {
        std::vector<std::string_view> views;
        size_t L = std::max(avg_line_len, size_t(4));
        views.reserve(total_size / L + 1024);

        // Parallel read + scan: each thread reads its slice of each file with
        // pread(), then scans for '\n' in its slice.  Parallelising the read
        // distributes the page-fault demand-allocation work across cores and
        // saturates the memory bus more efficiently than a single-threaded read.
        int nt = omp_get_max_threads();
        std::unique_ptr<char, void(*)(void*)> fast_buf((char*)std::malloc(std::max(total_size, size_t(1))), std::free);
        if (!fast_buf) { fprintf(stderr, "parsort: malloc(%zu): %s\n", total_size, strerror(errno)); return 1; }

        std::vector<std::vector<std::string_view>> local_views(nt);
        for (auto& lv : local_views) lv.reserve(total_size / L / (size_t)nt + 1024);

        size_t buf_off = 0;
        for (const char* path : files) {
            int fd = open(path, O_RDONLY);
            if (fd < 0) { fprintf(stderr, "parsort: %s: %s\n", path, strerror(errno)); return 1; }
            struct stat st; fstat(fd, &st);
            size_t flen = (size_t)st.st_size;
            char* fbuf = fast_buf.get() + buf_off;

            size_t chunk = (flen + (size_t)nt - 1) / (size_t)nt;
            #pragma omp parallel for schedule(static) num_threads(nt)
            for (int t = 0; t < nt; ++t) {
                size_t lo = (size_t)t * chunk;
                size_t hi = std::min(lo + chunk, flen);
                if (lo >= flen) continue;
                // pread this thread's slice
                size_t done = 0, len = hi - lo;
                while (done < len) {
                    ssize_t nr = pread(fd, fbuf + lo + done, len - done, (off_t)(lo + done));
                    if (nr <= 0) break;
                    done += nr;
                }
                // Find first line start: thread 0 starts at 0; others skip the
                // partial line at the start of their slice.
                size_t ls = lo;
                if (t > 0 && lo < flen) {
                    const char* nl = (const char*)memchr(fbuf + lo, '\n', flen - lo);
                    ls = nl ? (size_t)(nl + 1 - fbuf) : flen;
                }
                // Scan lines whose start is within [ls, hi)
                const char* q = fbuf + ls;
                const char* end = fbuf + flen;
                while (ls < hi) {
                    const char* nl = (const char*)memchr(q, '\n', end - q);
                    if (!nl) {
                        if (ls < flen) local_views[t].emplace_back(fbuf + ls, flen - ls);
                        break;
                    }
                    local_views[t].emplace_back(fbuf + ls, (size_t)(nl - fbuf) - ls);
                    ls = (size_t)(nl + 1 - fbuf);
                    q = nl + 1;
                }
            }
            close(fd);
            buf_off += flen;
        }

        // Merge thread-local view lists into views[] preserving file order.
        size_t total_lines = 0;
        for (auto& lv : local_views) total_lines += lv.size();
        views.reserve(total_lines);
        for (int t = 0; t < nt; ++t)
            views.insert(views.end(), local_views[t].begin(), local_views[t].end());

        if (views.empty()) {
            if (out_fd != STDOUT_FILENO) close(out_fd);
            return 0;
        }

        double t1 = omp_get_wtime();
        if (use_pss(opts) && !opts.reverse) {
            // Common fast case: PSS algorithm, no reverse
            SVSS ss(views.data(), views.data() + views.size());
            talgo->fn(ss, 0);
        } else if (use_pss(opts) && opts.reverse) {
            // PSS then reverse
            SVSS ss(views.data(), views.data() + views.size());
            talgo->fn(ss, 0);
            std::reverse(views.begin(), views.end());
        } else {
            // Custom comparator path
            SortOpts opts_for_sort = opts;  // reverse already encoded in line_less
            if (opts.stable)
                std::stable_sort(views.begin(), views.end(),
                    [&opts_for_sort](std::string_view a, std::string_view b){
                        return line_less(a, b, opts_for_sort);
                    });
            else
                std::sort(views.begin(), views.end(),
                    [&opts_for_sort](std::string_view a, std::string_view b){
                        return line_less(a, b, opts_for_sort);
                    });
        }
        double t2 = omp_get_wtime();

        // Write output with record separator and -u filtering
        char rsep = opts.record_sep();
        std::string_view prev_sv;
        bool first_line = true;
        SortOpts opts_cmp = opts; opts_cmp.reverse = false;  // for -u comparison
        auto write_all = [&](const void* p, size_t n) {
            const char* cp = (const char*)p;
            while (n > 0) {
                ssize_t nw = write(out_fd, cp, n);
                if (nw <= 0) return;
                cp += nw; n -= (size_t)nw;
            }
        };

        // For -z or -u or custom output fd, use write() loop instead of writev
        if (rsep != '\n' || opts.unique || out_fd != STDOUT_FILENO) {
            for (size_t i = 0; i < views.size(); ++i) {
                std::string_view sv = views[i];
                if (opts.unique) {
                    if (!first_line && line_cmp(sv, prev_sv, opts_cmp) == 0)
                        continue;
                    first_line = false;
                    prev_sv = sv;
                }
                write_all(sv.data(), sv.size());
                write_all(&rsep, 1);
            }
        } else {
            // Fast writev path for the common case (\n separator, stdout, no -u)
            static const char NL = '\n';
            const int BATCH = 512;
            struct iovec iov[BATCH * 2];
            double tw_build = 0, tw_write = 0;
            for (size_t base = 0; base < views.size(); base += BATCH) {
                size_t end = std::min(base + (size_t)BATCH, views.size());
                int n = 0;
                double _tb = timing ? omp_get_wtime() : 0;
                for (size_t i = base; i < end; ++i) {
                    iov[n].iov_base = const_cast<char*>(views[i].data());
                    iov[n].iov_len  = views[i].size(); ++n;
                    iov[n].iov_base = const_cast<char*>(&NL);
                    iov[n].iov_len  = 1; ++n;
                }
                double _tw = timing ? omp_get_wtime() : 0;
                if (writev(out_fd, iov, n) < 0) break;
                if (timing) { tw_build += _tw - _tb; tw_write += omp_get_wtime() - _tw; }
            }
        }
        double t3 = omp_get_wtime();
        if (timing)
            fprintf(stderr,
                    "fast-path  total=%zu MiB  threads=%d  "
                    "read=%.3f(serial)  sort=%.3f(par-%d)  "
                    "write=%.3f(serial)  total=%.3f\n",
                    total_size >> 20, omp_get_max_threads(),
                    t1 - t0, t2 - t1, omp_get_max_threads(),
                    t3 - t2, t3 - t0);
        if (out_fd != STDOUT_FILENO) close(out_fd);
        return 0;
    }

    // ── Chunk/merge path ───────────────────────────────────────────────────
    if (timing) {
        size_t free_ram = get_avail_ram_bytes();
        fprintf(stderr,
            "chunk-path  budget=%zu MiB  chunk-size=%zu MiB  avg-line=%zu  "
            "workers=%d  avail-ram=%zu MiB  threads=%d\n",
            (budget_forced ? budget_forced : (size_t(100) << 20) * (size_t)n_workers) >> 20,
            chunk_size >> 20, avg_line_len,
            n_workers, free_ram >> 20, n_threads_avail);
        mem_report("startup");
    }

    double t1 = omp_get_wtime();
    auto chunks = sort_all_chunks(files, chunk_size, talgo, timing, n_workers, opts);
    double t2 = omp_get_wtime();

    if (chunks.empty()) {
        if (out_fd != STDOUT_FILENO) close(out_fd);
        return 0;
    }

    size_t total_chunk_bytes = 0;
    for (const auto& c : chunks) total_chunk_bytes += c.size - c.data_offset;

    if (timing) {
        size_t concurrent_streams = (size_t)n_workers * chunks.size();
        size_t stream_bufsz = concurrent_streams > 0 ? chunk_size / concurrent_streams : (64u << 10);
        stream_bufsz = std::max(stream_bufsz, size_t(64u << 10));
        stream_bufsz = std::min(stream_bufsz, size_t(4u  << 20));
        fprintf(stderr,
            "  chunks on disk: %zu chunks  total=%zu MiB  "
            "stream_buf=%zu KiB  total_merge_mem=%zu MiB\n",
            chunks.size(), total_chunk_bytes >> 20,
            stream_bufsz >> 10,
            (concurrent_streams * stream_bufsz) >> 20);
        mem_report("before merge");
    }

    if (chunks.size() == 1 && !opts.unique) {
        double tp = timing ? omp_get_wtime() : 0;
        if (opts.reverse) {
            // Reverse the single chunk's sorted output
            reverse_cat(chunks[0].fd,
                        chunks[0].data_offset,
                        chunks[0].size - chunks[0].data_offset,
                        out_fd, '\n');
        } else {
            off_t off = (off_t)chunks[0].data_offset;
            if (out_fd == STDOUT_FILENO) {
                while (off < (off_t)chunks[0].size)
                    if (sendfile(out_fd, chunks[0].fd, &off,
                                  chunks[0].size - (size_t)off) <= 0) break;
            } else {
                // out_fd may not support sendfile as dst; use read/write
                const size_t RBSZ = 4u << 20;
                std::vector<char> rbuf(RBSZ);
                while (off < (off_t)chunks[0].size) {
                    size_t want = std::min(RBSZ, chunks[0].size - (size_t)off);
                    ssize_t nr = pread(chunks[0].fd, rbuf.data(), want, off);
                    if (nr <= 0) break;
                    const char* p = rbuf.data(); size_t rem = (size_t)nr;
                    while (rem > 0) {
                        ssize_t nw = write(out_fd, p, rem);
                        if (nw <= 0) goto done_single;
                        p += nw; rem -= (size_t)nw;
                    }
                    off += nr;
                }
                done_single:;
            }
        }
        if (timing)
            fprintf(stderr, "chunk-path  chunks=1  "
                    "sort=%.3f  print=%.3f  total=%.3f\n",
                    t2 - t1, omp_get_wtime() - tp, omp_get_wtime() - t0);
        if (out_fd != STDOUT_FILENO) close(out_fd);
        return 0;
    }

    // Divide output into ~64 MiB blocks; at least n_workers blocks so all
    // workers stay busy from the start.
    const size_t MERGE_BLOCK = MergeOutputQueue::BLOCK_SIZE;
    int n_merge_blocks = std::max(n_workers,
        (int)((total_chunk_bytes + MERGE_BLOCK - 1) / MERGE_BLOCK));
    auto splitters    = compute_splitters(chunks, n_merge_blocks, opts);
    int  actual_blocks = (int)splitters.size() + 1;

    // max_inflight = n_workers*2: at most 2 pipeline stages of in-memory blocks
    MergeOutputQueue moq(actual_blocks, n_workers * 2);

    // For -r in multi-chunk path: printer writes ascending output to a tmpfile,
    // then we reverse_cat it to out_fd.
    TmpFile rev_tmp;
    int printer_fd = out_fd;
    if (opts.reverse) {
        printer_fd = rev_tmp.fd;
    }

    // Printer: drains blocks in order → printer_fd.
    std::thread printer([&]() {
        double total_wait = 0, total_write = 0;
        int block_num = 0;
        for (;;) {
            double tw0 = timing ? omp_get_wtime() : 0;
            MergeBlock b = moq.next();
            double tw = timing ? omp_get_wtime() - tw0 : 0;
            if (!b.data) break;
            total_wait += tw;
            double ts = timing ? omp_get_wtime() : 0;
            const char* p = b.data; size_t rem = b.size;
            while (rem > 0) {
                ssize_t nw = write(printer_fd, p, rem);
                if (nw <= 0) { perror("parsort: write stdout"); break; }
                p += nw; rem -= nw;
            }
            if (timing) {
                double tw_w = omp_get_wtime() - ts;
                total_write += tw_w;
                fprintf(stderr, "  print[%3d]  wait=%6.3f  write=%6.3f  sz=%zu MiB\n",
                        block_num, tw, tw_w, b.size >> 20);
            }
            free(b.data);
            ++block_num;
        }
        if (timing)
            fprintf(stderr, "  printer  total_wait=%.3f  total_write=%.3f\n",
                    total_wait, total_write);
    });

    double t3 = omp_get_wtime();
    parallel_merge(chunks, splitters, n_workers, chunk_size, timing, moq, opts);
    printer.join();
    double t5 = omp_get_wtime();

    // If -r was active, reverse the collected ascending output
    if (opts.reverse) {
        rev_tmp.seal();
        reverse_cat(rev_tmp.fd, 0, rev_tmp.size, out_fd, '\n');
    }

    if (out_fd != STDOUT_FILENO) close(out_fd);

    if (timing)
        fprintf(stderr,
                "chunk-path  chunks=%zu  merge-blocks=%d  workers=%d  "
                "phase1=%.3f  sample=%.3f  merge+print=%.3f  total=%.3f\n",
                chunks.size(), actual_blocks, n_workers,
                t2 - t1, t3 - t2, t5 - t3, t5 - t0);

    return 0;
}
