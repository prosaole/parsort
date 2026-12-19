#include <time.h>
// extsort.cpp - external bucket sort, -m merge and streaming -c (see extsort.hpp).
#include "extsort.hpp"
#include "engine.hpp"
#include "io.hpp"
#include "tmpfiles.hpp"
#include "phase.hpp"
#include "piperead.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace parsort {

// ---------------------------------------------------------------------------
// memory budget
// ---------------------------------------------------------------------------
static double meminfo_kb(const char* key) {
    FILE* f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[256];
    double v = -1;
    size_t kl = strlen(key);
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, key, kl) && line[kl] == ':') { v = atof(line + kl + 1); break; }
    fclose(f);
    return v;
}

size_t default_sort_size() {
    size_t size = SIZE_MAX;
    struct rlimit rl;
    if (getrlimit(RLIMIT_DATA, &rl) == 0 && rl.rlim_cur < size) size = rl.rlim_cur;
    if (getrlimit(RLIMIT_AS, &rl) == 0 && rl.rlim_cur < size) size = rl.rlim_cur;
    size /= 2;
    if (getrlimit(RLIMIT_RSS, &rl) == 0 && rl.rlim_cur / 16 * 15 < size) size = rl.rlim_cur / 16 * 15;
    double total = (double)sysconf(_SC_PHYS_PAGES) * (double)sysconf(_SC_PAGESIZE);
    double avail = meminfo_kb("MemAvailable");
    avail = avail >= 0 ? avail * 1024 : (double)sysconf(_SC_AVPHYS_PAGES) * (double)sysconf(_SC_PAGESIZE);
    double mem = std::max(avail, total / 8);
    if (total * 0.75 < (double)size) size = (size_t)(total * 0.75);
    if (mem < (double)size) size = (size_t)mem;
    const size_t MIN_SORT_SIZE = 16 * (2 + sizeof(Line));
    return std::max(size, MIN_SORT_SIZE);
}

// ---------------------------------------------------------------------------
// streaming line reader (input file, stdin or temporary file)
// ---------------------------------------------------------------------------
class LineReader {
public:
    using ReadFn = std::function<ssize_t(char*, size_t)>;
    explicit LineReader(ReadFn rd) : rd_(std::move(rd)) { buf_.resize(1 << 16); }
    // next line; valid until the following call.  false at end.
    bool next(Line& l) {
        const char eol = g_cfg.eolchar;
        for (;;) {
            char* e = (char*)memchr(buf_.data() + pos_, eol, end_ - pos_);
            if (!e && eof_ && end_ > pos_) {      // final line without delimiter
                if (end_ == buf_.size()) buf_.resize(buf_.size() + 1);
                e = buf_.data() + end_;
                end_++;
            }
            if (e) {
                *e = '\0';
                l = Line{buf_.data() + pos_, (size_t)(e - (buf_.data() + pos_)), nullptr, nullptr};
                init_line_keys(l);
                pos_ = (size_t)(e - buf_.data()) + 1;
                return true;
            }
            if (eof_) return false;
            // move the partial line to the front, grow if needed, read more
            if (pos_ > 0) {
                memmove(buf_.data(), buf_.data() + pos_, end_ - pos_);
                end_ -= pos_;
                pos_ = 0;
            }
            if (end_ == buf_.size()) buf_.resize(buf_.size() * 2);
            ssize_t r = rd_(buf_.data() + end_, buf_.size() - end_);
            if (r <= 0) eof_ = true;
            else end_ += (size_t)r;
        }
    }
private:
    ReadFn rd_;
    std::vector<char> buf_;
    size_t pos_ = 0, end_ = 0;
    bool eof_ = false;
};

static ssize_t read_fd(int fd, const char* name, char* p, size_t n) {
    for (;;) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) die("read failed: %s: %s", name, strerror(errno));
        return r;
    }
}

// An input of a merge: an input file (fd) or a piece of a temporary store.
struct MergeInput {
    std::string name;                 // input file name ("-" = stdin), if !store
    int fd = -1;                      // pre-opened input fd (-m)
    std::shared_ptr<TmpStore> store;  // temporary data (one piece)
    Piece piece;
};

class Source {
public:
    explicit Source(MergeInput& in) : in_(in) {
        if (in.store) {
            in.store->finish_writing();
            in.store->begin_read(in.piece);
            TmpStore* t = in.store.get();
            lr_ = std::make_unique<LineReader>([t](char* p, size_t n) { return t->read(p, n); });
        } else {
            if (in.fd < 0) {
                in.fd = in.name == "-" ? STDIN_FILENO : open(in.name.c_str(), O_RDONLY | O_CLOEXEC);
                if (in.fd < 0) die("cannot read: %s: %s", in.name.c_str(), strerror(errno));
            }
            int fd = in.fd;
            std::string nm = in.name;
            lr_ = std::make_unique<LineReader>([fd, nm](char* p, size_t n) { return read_fd(fd, nm.c_str(), p, n); });
        }
    }
    bool next(Line& l) { return lr_->next(l); }
    void finish() {
        if (in_.store) { in_.store->end_read(); in_.store.reset(); }
        else if (in_.fd > STDIN_FILENO) { close(in_.fd); in_.fd = -1; }
    }
private:
    MergeInput& in_;
    std::unique_ptr<LineReader> lr_;
};

// Collects lines and hands them to an Output (with -u) or a temporary store.
class Sink {
public:
    Sink(Output* out, TmpStore* st, int P) : out_(out), st_(st), P_(P) {}
    void put(const Line& l) {
        if (st_) { st_->write_line(l.text, l.len); return; }
        offs_.push_back(text_.size());
        text_.insert(text_.end(), l.text, l.text + l.len);
        text_.push_back('\0');
        if (text_.size() >= (1u << 20)) flush();
    }
    void flush() {
        if (st_ || offs_.empty()) return;
        LineVec v(offs_.size());
        for (size_t i = 0; i < offs_.size(); ++i) {
            size_t end = i + 1 < offs_.size() ? offs_[i + 1] - 1 : text_.size() - 1;
            v[i] = Line{text_.data() + offs_[i], end - offs_[i], nullptr, nullptr};
            init_line_keys(v[i]);
        }
        out_->emit(v.data(), v.size(), P_);
        offs_.clear();
        text_.clear();
    }
private:
    Output* out_;
    TmpStore* st_;
    int P_;
    std::vector<char> text_;
    std::vector<size_t> offs_;
};

// k-way merge of INPUTS (in order; ties -> earlier input first) into SINK.
static void merge_now(std::vector<MergeInput>& inputs, Sink& sink) {
    size_t k = inputs.size();
    std::vector<std::unique_ptr<Source>> src;
    for (auto& in : inputs) src.push_back(std::make_unique<Source>(in));
    std::vector<Line> cur(k);
    std::vector<size_t> heap;
    for (size_t i = 0; i < k; ++i)
        if (src[i]->next(cur[i])) heap.push_back(i);
    auto gt = [&](size_t a, size_t b) {
        int c = compare(cur[a], cur[b]);
        return c > 0 || (c == 0 && a > b);
    };
    std::make_heap(heap.begin(), heap.end(), gt);
    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), gt);
        size_t i = heap.back();
        sink.put(cur[i]);
        if (src[i]->next(cur[i])) std::push_heap(heap.begin(), heap.end(), gt);
        else heap.pop_back();
    }
    sink.flush();
    for (auto& s : src) s->finish();
}

// file descriptors we may use for temporary data / merge inputs
static size_t fd_budget() {
    struct rlimit rl;
    size_t lim = 1024;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) lim = (size_t)rl.rlim_cur;
    return lim > 24 ? lim - 16 : 8;   // reserve: stdio, inputs, pipes to (de)compressors
}

// Merge INPUTS to OUT, using intermediate temporary stores while there are
// more than NMERGE inputs (consecutive groups keep the order -> stable).
static void merge_multilevel(std::vector<MergeInput> inputs, Output* out, size_t nmerge, int P) {
    // each open input needs <= 3 fds (store: 1 after writing, decompressor pipes: 2)
    size_t budget = fd_budget();
    nmerge = std::max<size_t>(2, std::min(nmerge, budget / 4));
    while (inputs.size() > nmerge) {
        std::vector<MergeInput> next;
        size_t groups = (inputs.size() + nmerge - 1) / nmerge;
        if (groups + nmerge > budget / 3) {
            // not enough descriptors to keep one store per group: merge the
            // first NMERGE inputs into a store, then that store together with
            // the next NMERGE-1 inputs, and so on (order preserved -> stable)
            std::vector<MergeInput> grp(inputs.begin(), inputs.begin() + nmerge);
            size_t pos = nmerge;
            for (;;) {
                auto st = std::make_shared<TmpStore>();
                st->begin_piece();
                Sink sink(nullptr, st.get(), P);
                merge_now(grp, sink);
                MergeInput m;
                m.piece = st->end_piece();
                st->finish_writing();
                m.store = st;
                if (inputs.size() - pos + 1 <= nmerge) {
                    next.push_back(m);
                    next.insert(next.end(), inputs.begin() + pos, inputs.end());
                    break;
                }
                grp.assign(1, m);
                grp.insert(grp.end(), inputs.begin() + pos, inputs.begin() + pos + nmerge - 1);
                pos += nmerge - 1;
            }
            inputs.swap(next);
            continue;
        }
        for (size_t g = 0; g < inputs.size(); g += nmerge) {
            std::vector<MergeInput> grp(inputs.begin() + g, inputs.begin() + std::min(inputs.size(), g + nmerge));
            if (grp.size() == 1) { next.push_back(grp[0]); continue; }
            auto st = std::make_shared<TmpStore>();
            st->begin_piece();
            Sink sink(nullptr, st.get(), P);
            merge_now(grp, sink);
            MergeInput m;
            m.piece = st->end_piece();
            st->finish_writing();
            m.store = st;
            next.push_back(m);
        }
        inputs.swap(next);
    }
    Sink sink(out, nullptr, P);
    merge_now(inputs, sink);
}

static std::vector<int> open_inputs(const std::vector<std::string>& files) {
    std::vector<int> fds;
    for (const std::string& f : files) {
        int fd = (f == "-") ? STDIN_FILENO : open(f.c_str(), O_RDONLY);
        if (fd < 0) die("cannot read: %s: %s", f.c_str(), strerror(errno));
        fds.push_back(fd);
    }
    return fds;
}

// ---------------------------------------------------------------------------
// external sort with buckets
// ---------------------------------------------------------------------------
struct Splitter {
    std::string text;
    Line line;
};

// A bucket: one unlinked temporary store holding pieces (sorted runs, in
// input order), plus a small sample of its lines for re-splitting.
struct Bucket {
    std::unique_ptr<TmpStore> store;
    std::vector<Piece> pieces;
    size_t bytes = 0;
    bool equal = false;                 // all lines compare equal (equality bucket)
    std::vector<std::string> sample;
    size_t seen = 0;
};

static void make_splitters(std::vector<std::string>& sample, size_t max_spl, std::vector<Splitter>& spl) {
    std::vector<Line> L(sample.size());
    for (auto& s : sample) s.push_back('\0');
    for (size_t i = 0; i < sample.size(); ++i) {
        L[i] = Line{sample[i].data(), sample[i].size() - 1, nullptr, nullptr};
        init_line_keys(L[i]);
    }
    std::stable_sort(L.begin(), L.end(), [](const Line& a, const Line& b) { return compare(a, b) < 0; });
    size_t n = L.size(), nb = std::min(max_spl + 1, n);
    spl.clear();
    for (size_t i = 1; i < nb; ++i) {
        const Line& c = L[i * n / nb];
        if (!spl.empty() && compare(spl.back().line, c) == 0) continue;
        spl.push_back(Splitter{std::string(c.text, c.len), Line{}});
    }
    if (spl.empty() && n > 0) spl.push_back(Splitter{std::string(L[n / 2].text, L[n / 2].len), Line{}});
    for (auto& s : spl) {
        s.text.push_back('\0');
        s.line = Line{s.text.data(), s.text.size() - 1, nullptr, nullptr};
        init_line_keys(s.line);
    }
}

// bucket index for LINE: 2j for the open interval (s[j-1], s[j]), 2j+1 for == s[j]
static size_t bucket_of(const Line& l, const std::vector<Splitter>& spl) {
    size_t lo = 0, hi = spl.size();
    while (lo < hi) {                       // first splitter >= l
        size_t mid = (lo + hi) / 2;
        if (compare(spl[mid].line, l) < 0) lo = mid + 1; else hi = mid;
    }
    if (lo < spl.size() && compare(spl[lo].line, l) == 0) return 2 * lo + 1;
    return 2 * lo;
}

// Appends lines (one sorted run, in order) to buckets: at most one piece open
// at a time because the run is sorted (=> at most one compressor process).
class BucketWriter {
public:
    BucketWriter(std::vector<Bucket>& b, const std::vector<Splitter>& spl) : b_(b), spl_(spl) {}
    void put(const Line& l) {
        size_t k = cur_ != SIZE_MAX && fits(l, cur_) ? cur_ : bucket_of(l, spl_);
        if (k != cur_) {
            close_piece();
            cur_ = k;
            Bucket& bk = b_[k];
            if (!bk.store) bk.store = std::make_unique<TmpStore>();
            bk.store->begin_piece();
            n_in_piece_ = 0;
        }
        Bucket& bk = b_[k];
        bk.store->write_line(l.text, l.len);
        // keep a sample: every 64th line of a piece plus its first line
        if ((n_in_piece_++ & 63) == 0 && bk.sample.size() < 4096) bk.sample.emplace_back(l.text, l.len);
    }
    void close_piece() {
        if (cur_ == SIZE_MAX) return;
        Bucket& bk = b_[cur_];
        Piece p = bk.store->end_piece();
        bk.bytes += p.bytes;
        bk.pieces.push_back(p);
        cur_ = SIZE_MAX;
    }
private:
    bool fits(const Line& l, size_t k) {   // still in bucket k?  (sorted input: cheap check)
        if (k % 2 == 1) return compare(l, spl_[k / 2].line) == 0;
        size_t j = k / 2;
        if (j < spl_.size() && compare(l, spl_[j].line) >= 0) return false;
        return j == 0 || compare(l, spl_[j - 1].line) > 0;
    }
    std::vector<Bucket>& b_;
    const std::vector<Splitter>& spl_;
    size_t cur_ = SIZE_MAX;
    size_t n_in_piece_ = 0;
};

static size_t max_splitters() {
    // stores: 2 fds each (+1 pipe while a piece is compressed); keep re-split
    // levels inside the budget (parent store + children)
    size_t nb = fd_budget() / 3;
    size_t s = nb > 3 ? (nb - 3) / 2 : 1;
    s = std::min<size_t>(s, g_tiny_chunks ? 4 : 15);
    if (const char* e = getenv("PARSORT_BUCKETS")) s = std::max(0, atoi(e) - 1);
    return std::max<size_t>(1, s);
}

// Output bucket B (recursively re-splitting it if it does not fit in memory).
static void process_bucket(Bucket& B, size_t chunk, Output& out, int P, int depth) {
    if (B.pieces.empty()) return;
    B.store->finish_writing();
    if (B.bytes <= chunk || (B.pieces.size() == 1 && B.bytes <= 2 * chunk)) {
        auto buf = std::make_unique<CharBuf>();
        buf->resize(B.bytes + 1);
        size_t got = 0;
        for (auto& p : B.pieces) {
            B.store->begin_read(p);
            for (;;) {
                if (got == buf->size()) buf->resize(buf->size() + (1 << 16));
                ssize_t r = B.store->read(buf->data() + got, buf->size() - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            B.store->end_read();
        }
        buf->resize(got);
        B.store.reset();
        InputData in;
        bool nul = false;
        split_lines(*buf, in.lines, P, nul);
        in.has_nul = nul;
        in.buffers.push_back(std::move(buf));
        // pieces are sorted runs in input order: a stable sort of their
        // concatenation gives GNU's order (equality buckets need none)
        if (!B.equal && B.pieces.size() > 1) sort_lines(in, P);
        out.emit(in.lines.data(), in.lines.size(), P);
        return;
    }
    if (B.equal) {                    // all lines equal: stream them in input order
        Sink sink(&out, nullptr, P);
        for (auto& p : B.pieces) {
            B.store->begin_read(p);
            TmpStore* t = B.store.get();
            LineReader lr([t](char* q, size_t n) { return t->read(q, n); });
            Line l;
            while (lr.next(l)) sink.put(l);
            B.store->end_read();
        }
        sink.flush();
        B.store.reset();
        return;
    }
    // re-split: splitters from the bucket's own sample; one sequential pass
    std::vector<Splitter> spl;
    make_splitters(B.sample, max_splitters(), spl);
    std::vector<Bucket> sub(2 * spl.size() + 1);
    for (size_t i = 0; i < sub.size(); ++i) sub[i].equal = (i % 2 == 1);
    BucketWriter bw(sub, spl);
    for (auto& p : B.pieces) {
        B.store->begin_read(p);
        TmpStore* t = B.store.get();
        LineReader lr([t](char* q, size_t n) { return t->read(q, n); });
        Line l;
        while (lr.next(l)) bw.put(l);
        bw.close_piece();             // sub-pieces never span parent pieces
        B.store->end_read();
    }
    B.store.reset();
    for (auto& sb : sub)
        if (sb.store) sb.store->finish_writing();   // keep only the read descriptors
    std::vector<std::string>().swap(B.sample);
    if (g_verbose)
        fprintf(stderr, "parsort: re-split bucket (%zu bytes, %zu pieces) into %zu at depth %d\n",
                B.bytes, B.pieces.size(), sub.size(), depth);
    for (auto& sb : sub) process_bucket(sb, chunk, out, P, depth + 1);
}

void sort_files(const Options& opt, int P) {
    size_t budget = opt.sort_size ? opt.sort_size : default_sort_size();
    size_t chunk = std::max<size_t>(budget / 2, 1);
    const bool verbose = getenv("PARSORT_VERBOSE") != nullptr;

    // Fast path: regular files whose total size fits in the chunk.
    bool all_regular = true;
    size_t total = 0;
    for (const std::string& f : opt.files) {
        struct stat st;
        if (f == "-" ? fstat(STDIN_FILENO, &st) != 0 : stat(f.c_str(), &st) != 0) { all_regular = false; break; }
        if (!S_ISREG(st.st_mode)) { all_regular = false; break; }
        total += (size_t)st.st_size;
    }
    if (all_regular && total <= chunk) {
        // in-memory; the data stays allocated until exit (no serial teardown)
        InputData& in = *new InputData;
        double t0 = now_wall();
        {
            PhaseScope ph("read");
            const char* rm = getenv("PARSORT_READ");   // pread = previous parallel-pread reader
            if (rm && !strcmp(rm, "pread")) read_inputs(opt.files, in, P);
            else read_inputs_pipelined(opt.files, in, P);
        }
        double t1 = now_wall();
        const char* engine = sort_lines(in, P);
        double t2 = now_wall();
        write_output(in.lines, opt.outfile, P);
        double t3 = now_wall();
        if (verbose) fprintf(stderr, "parsort: in-memory engine=%s threads=%d lines=%zu read=%.3fs sort=%.3fs write=%.3fs\n",
                             engine, P, in.lines.size(), t1 - t0, t2 - t1, t3 - t2);
        return;
    }

    PipeReader cr(opt.files);                        // all readable, or exit 2
    tmp_init(opt.temp_dirs, opt.compress_program);
    PhaseScope ph_p1("external phase 1 (chunks -> bucket pieces)");

    std::vector<Splitter> spl;
    std::vector<Bucket> buckets;
    size_t runs = 0;
    bool single = false;
    InputData first;
    std::unique_ptr<BucketWriter> bw;

    for (;;) {
        InputData in;
        if (!cr.read_chunk(in, P, chunk)) break;
        sort_lines(in, P);
        if (runs == 0 && cr.at_end()) {       // everything fit into one chunk
            single = true;
            first = std::move(in);
            break;
        }
        if (runs == 0) {
            // splitters: evenly spaced lines of the first sorted chunk
            std::vector<std::string> sample;
            size_t n = in.lines.size(), want = std::min<size_t>(n, 4096);
            for (size_t i = 0; i < want; ++i) {
                const Line& c = in.lines[i * n / want];
                sample.emplace_back(c.text, c.len);
            }
            make_splitters(sample, std::min(max_splitters(), std::max<size_t>(1, n / 8)), spl);
            buckets.resize(2 * spl.size() + 1);
            for (size_t i = 0; i < buckets.size(); ++i) buckets[i].equal = (i % 2 == 1);
            bw = std::make_unique<BucketWriter>(buckets, spl);
        }
        for (const Line& l : in.lines) bw->put(l);
        bw->close_piece();
        ++runs;
    }
    for (auto& B : buckets)
        if (B.store) B.store->finish_writing();   // keep only the read descriptor

    if (single || runs == 0) {
        write_output(first.lines, opt.outfile, P);
        if (verbose) fprintf(stderr, "parsort: in-memory (one chunk) lines=%zu\n", first.lines.size());
        return;
    }
    if (verbose)
        fprintf(stderr, "parsort: external runs=%zu buckets=%zu chunk=%zu\n", runs, buckets.size(), chunk);
    ph_p1.end();
    // phase 2: buckets in order
    PhaseScope ph_p2("external phase 2 (buckets -> output)");
    Output out(opt.outfile);
    for (auto& B : buckets) process_bucket(B, chunk, out, P, 0);
    out.close_output();
}

// ---------------------------------------------------------------------------
// -m
// ---------------------------------------------------------------------------
void merge_files(const Options& opt, int P) {
    // check that all inputs are readable (like GNU), but open them only when
    // they are merged (there may be more inputs than file descriptors)
    std::vector<int> fds;
    for (const std::string& f : opt.files) {
        int fd = f == "-" ? STDIN_FILENO : open(f.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) die("cannot read: %s: %s", f.c_str(), strerror(errno));
        fds.push_back(fd);
        if (fds.size() > 8 && fd > STDIN_FILENO) { close(fd); fds.back() = -1; }
    }
    tmp_init(opt.temp_dirs, opt.compress_program);
    std::vector<MergeInput> inputs;
    struct stat ost;
    bool have_out = opt.outfile && stat(opt.outfile, &ost) == 0;
    for (size_t i = 0; i < opt.files.size(); ++i) {
        MergeInput m;
        m.name = opt.files[i];
        m.fd = fds[i];
        struct stat st;
        bool same = have_out && (fds[i] >= 0 ? fstat(fds[i], &st) : stat(m.name.c_str(), &st)) == 0 &&
                    st.st_dev == ost.st_dev && st.st_ino == ost.st_ino;
        if (same && fds[i] < 0) {
            fds[i] = open(m.name.c_str(), O_RDONLY | O_CLOEXEC);
            if (fds[i] < 0) die("cannot read: %s: %s", m.name.c_str(), strerror(errno));
        }
        if (same) {
            // the output file is also an input: copy it first (like GNU)
            auto stt = std::make_shared<TmpStore>();
            stt->begin_piece();
            char b[1 << 16];
            ssize_t r;
            while ((r = read_fd(fds[i], m.name.c_str(), b, sizeof b)) > 0) stt->write(b, (size_t)r);
            if (fds[i] != STDIN_FILENO) close(fds[i]);
            m.piece = stt->end_piece();
            m.store = stt;
            m.fd = -1;
        }
        inputs.push_back(m);
    }
    Output out(opt.outfile);
    merge_multilevel(inputs, &out, opt.nmerge, P);
    out.close_output();
}

// ---------------------------------------------------------------------------
// -c / -C
// ---------------------------------------------------------------------------
bool check_file(const std::string& file, char checkonly) {
    int fd = file == "-" ? STDIN_FILENO : open(file.c_str(), O_RDONLY);
    if (fd < 0) die("cannot read: %s: %s", file.c_str(), strerror(errno));
    LineReader lr([fd, &file](char* p, size_t n) { return read_fd(fd, file.c_str(), p, n); });
    int nonunique = !g_cfg.unique;
    std::string prev_text;
    Line prev{}, cur;
    bool have = false;
    size_t lineno = 0;
    while (lr.next(cur)) {
        ++lineno;
        if (have && nonunique <= compare(prev, cur)) {
            if (checkonly == 'c') {
                fprintf(stderr, "%s: %s:%zu: disorder: ", program_name(), file.c_str(), lineno);
                fwrite(cur.text, 1, cur.len, stderr);
                fputc(g_cfg.eolchar, stderr);
            }
            return false;
        }
        prev_text.assign(cur.text, cur.len);
        prev_text.push_back('\0');
        prev = Line{prev_text.data(), cur.len, nullptr, nullptr};
        init_line_keys(prev);
        have = true;
    }
    return true;
}

} // namespace parsort
