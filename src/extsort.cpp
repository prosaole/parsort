#include <time.h>
// extsort.cpp - external bucket sort, -m merge and streaming -c (see extsort.hpp).
#include "extsort.hpp"
#include "engine.hpp"
#include "io.hpp"
#include "tmpfiles.hpp"
#include "phase.hpp"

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

// An input of a merge: an input file (fd) or a temporary file.
struct MergeInput {
    std::string name;      // input file name ("-" = stdin), if !is_tmp
    bool is_tmp = false;
    TmpFile tmp;
    int fd = -1;           // pre-opened input fd (-m)
};

class Source {
public:
    explicit Source(MergeInput& in) : in_(in) {
        if (in.is_tmp) {
            tr_ = std::make_unique<TmpReader>(in.tmp);
            TmpReader* t = tr_.get();
            lr_ = std::make_unique<LineReader>([t](char* p, size_t n) { return t->read(p, n); });
        } else {
            int fd = in.fd;
            std::string nm = in.name;
            lr_ = std::make_unique<LineReader>([fd, nm](char* p, size_t n) { return read_fd(fd, nm.c_str(), p, n); });
        }
    }
    bool next(Line& l) { return lr_->next(l); }
    void finish() {
        if (tr_) tr_->finish();
        if (!in_.is_tmp && in_.fd > STDIN_FILENO) { close(in_.fd); in_.fd = -1; }
    }
private:
    MergeInput& in_;
    std::unique_ptr<TmpReader> tr_;
    std::unique_ptr<LineReader> lr_;
};

// Collects merged lines and hands them to an Output (with -u) or a TmpWriter.
class Sink {
public:
    Sink(Output* out, TmpWriter* tw, int P) : out_(out), tw_(tw), P_(P) {}
    void put(const Line& l) {
        if (tw_) { tw_->write_line(l.text, l.len); return; }
        offs_.push_back(text_.size());
        text_.insert(text_.end(), l.text, l.text + l.len);
        text_.push_back('\0');
        if (text_.size() >= (1u << 20)) flush();
    }
    void flush() {
        if (tw_ || offs_.empty()) return;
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
    TmpWriter* tw_;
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
    for (auto& in : inputs)
        if (in.is_tmp) tmp_remove(in.tmp);
}

static size_t effective_nmerge(size_t nmerge) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        // each input may need a file + a pipe; keep a reserve for stdio etc.
        size_t maxk = rl.rlim_cur > 12 ? (size_t)(rl.rlim_cur - 10) / 3 : 2;
        nmerge = std::min(nmerge, std::max<size_t>(2, maxk));
    }
    return std::max<size_t>(2, nmerge);
}

// Merge INPUTS to OUT, using intermediate temporary files while there are
// more than NMERGE inputs (consecutive groups keep the order -> stable).
static void merge_multilevel(std::vector<MergeInput> inputs, Output* out, size_t nmerge, int P) {
    nmerge = effective_nmerge(nmerge);
    while (inputs.size() > nmerge) {
        std::vector<MergeInput> next;
        for (size_t g = 0; g < inputs.size(); g += nmerge) {
            std::vector<MergeInput> grp(inputs.begin() + g, inputs.begin() + std::min(inputs.size(), g + nmerge));
            if (grp.size() == 1) { next.push_back(grp[0]); continue; }
            TmpWriter tw;
            Sink sink(nullptr, &tw, P);
            merge_now(grp, sink);
            MergeInput m;
            m.is_tmp = true;
            m.tmp = tw.finish();
            next.push_back(m);
        }
        inputs.swap(next);
    }
    Sink sink(out, nullptr, P);
    merge_now(inputs, sink);
}

// ---------------------------------------------------------------------------
// sort
// ---------------------------------------------------------------------------
static std::vector<int> open_inputs(const std::vector<std::string>& files) {
    std::vector<int> fds;
    for (const std::string& f : files) {
        int fd = (f == "-") ? STDIN_FILENO : open(f.c_str(), O_RDONLY);
        if (fd < 0) die("cannot read: %s: %s", f.c_str(), strerror(errno));
        fds.push_back(fd);
    }
    return fds;
}

// Reads the concatenated inputs in chunks of whole lines (each file's last
// line gets a delimiter if it lacks one, as in GNU sort).
class ChunkReader {
public:
    ChunkReader(const std::vector<std::string>& files, std::vector<int> fds)
        : files_(files), fds_(std::move(fds)) {}
    // Fills BUF with >= LIMIT bytes of whole lines (unless the input ends).
    // Returns false when there is no more data.
    bool next(CharBuf& buf, size_t limit) {
        const char eol = g_cfg.eolchar;
        buf.clear();
        buf.insert(buf.end(), carry_.begin(), carry_.end());
        carry_.clear();
        while (fi_ < fds_.size()) {
            if (buf.size() >= limit) {
                // cut after the last delimiter; keep the rest for the next chunk
                const char* b = buf.data();
                const char* e = (const char*)memrchr(b, eol, buf.size());
                if (e) {
                    size_t cut = (size_t)(e - b) + 1;
                    carry_.assign(buf.begin() + cut, buf.end());
                    buf.resize(cut);
                    return true;
                }
            }
            size_t old = buf.size();
            size_t want = limit > old ? std::min<size_t>(limit - old, size_t(1) << 26) : 4096;
            buf.resize(old + want);
            ssize_t r = read_fd(fds_[fi_], files_[fi_].c_str(), buf.data() + old, want);
            buf.resize(old + (r > 0 ? (size_t)r : 0));
            if (r <= 0) {   // end of this file
                if (fds_[fi_] != STDIN_FILENO) close(fds_[fi_]);
                ++fi_;
                if (buf.size() > 0 && buf.back() != eol && file_has_data_) buf.push_back(eol);
                file_has_data_ = false;
            } else
                file_has_data_ = true;
        }
        if (!buf.empty() && buf.back() != eol) buf.push_back(eol);
        return !buf.empty();
    }
    bool at_end() const { return fi_ >= fds_.size() && carry_.empty(); }
private:
    const std::vector<std::string>& files_;
    std::vector<int> fds_;
    size_t fi_ = 0;
    std::vector<char> carry_;
    bool file_has_data_ = false;
};

struct Splitter {
    std::string text;
    Line line;
};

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
            read_inputs(opt.files, in, P);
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

    std::vector<int> fds = open_inputs(opt.files);   // all readable, or exit 2
    tmp_init(opt.temp_dirs, opt.compress_program);
    ChunkReader cr(opt.files, fds);
    PhaseScope ph_p1("external phase 1 (chunks -> bucket pieces)");

    std::vector<Splitter> spl;
    std::vector<std::vector<MergeInput>> buckets;    // bucket -> pieces in run order
    std::vector<size_t> bucket_bytes;
    size_t runs = 0;
    bool single = false;
    InputData first;

    for (;;) {
        auto buf = std::make_unique<CharBuf>();
        if (!cr.next(*buf, chunk)) break;
        InputData in;
        split_lines(*buf, in.lines, P, in.has_nul);
        in.buffers.push_back(std::move(buf));
        sort_lines(in, P);
        if (runs == 0 && cr.at_end()) {       // everything fit into one chunk
            single = true;
            first = std::move(in);
            break;
        }
        if (runs == 0) {
            // splitters: evenly spaced lines of the first sorted chunk, deduplicated
            size_t n = in.lines.size();
            size_t nb = std::min<size_t>(g_tiny_chunks ? 4 : 16, std::max<size_t>(1, n / 8));
            if (const char* e = getenv("PARSORT_BUCKETS")) nb = std::max(1, atoi(e));
            for (size_t i = 1; i < nb; ++i) {
                const Line& c = in.lines[i * n / nb];
                if (!spl.empty() && compare(spl.back().line, c) == 0) continue;
                spl.push_back(Splitter{std::string(c.text, c.len), Line{}});
            }
            for (auto& s : spl) {
                s.text.push_back('\0');
                s.line = Line{s.text.data(), s.text.size() - 1, nullptr, nullptr};
                init_line_keys(s.line);
            }
            buckets.resize(2 * spl.size() + 1);
            bucket_bytes.assign(buckets.size(), 0);
        }
        // cut the sorted chunk into pieces: open bucket 2j = (s[j-1], s[j]),
        // equality bucket 2j+1 = [s[j]]
        size_t j = 0;
        const LineVec& L = in.lines;
        size_t i = 0;
        while (i < L.size()) {
            while (j < spl.size() && compare(L[i], spl[j].line) > 0) ++j;
            size_t b = (j < spl.size() && compare(L[i], spl[j].line) == 0) ? 2 * j + 1 : 2 * j;
            TmpWriter tw;
            size_t k = i;
            for (; k < L.size(); ++k) {
                if (b % 2 == 1) { if (compare(L[k], spl[j].line) != 0) break; }
                else if (j < spl.size() && compare(L[k], spl[j].line) >= 0) break;
                tw.write_line(L[k].text, L[k].len);
            }
            MergeInput m;
            m.is_tmp = true;
            m.tmp = tw.finish();
            bucket_bytes[b] += m.tmp.bytes;
            buckets[b].push_back(m);
            i = k;
        }
        ++runs;
    }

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
    for (size_t b = 0; b < buckets.size(); ++b) {
        auto& pieces = buckets[b];
        if (pieces.empty()) continue;
        if (bucket_bytes[b] <= chunk || pieces.size() == 1) {
            auto buf = std::make_unique<CharBuf>();
            buf->reserve(bucket_bytes[b] + 1);
            for (auto& p : pieces) {
                TmpReader tr(p.tmp);
                size_t old = buf->size();
                buf->resize(old + p.tmp.bytes + 1);
                size_t got = 0;
                for (;;) {
                    if (old + got == buf->size()) buf->resize(buf->size() + (1 << 16));
                    ssize_t r = tr.read(buf->data() + old + got, buf->size() - old - got);
                    if (r <= 0) break;
                    got += (size_t)r;
                }
                buf->resize(old + got);
                tr.finish();
                tmp_remove(p.tmp);
            }
            InputData in;
            split_lines(*buf, in.lines, P, in.has_nul);
            in.buffers.push_back(std::move(buf));
            // pieces are sorted runs in input order: a stable sort of their
            // concatenation gives GNU's order (equality buckets need none)
            if (b % 2 == 0 && pieces.size() > 1) sort_lines(in, P);
            out.emit(in.lines.data(), in.lines.size(), P);
        } else {
            merge_multilevel(pieces, &out, opt.nmerge, P);
        }
    }
    out.close_output();
}

// ---------------------------------------------------------------------------
// -m
// ---------------------------------------------------------------------------
void merge_files(const Options& opt, int P) {
    std::vector<int> fds = open_inputs(opt.files);
    tmp_init(opt.temp_dirs, opt.compress_program);
    std::vector<MergeInput> inputs;
    struct stat ost;
    bool have_out = opt.outfile && stat(opt.outfile, &ost) == 0;
    for (size_t i = 0; i < opt.files.size(); ++i) {
        MergeInput m;
        m.name = opt.files[i];
        m.fd = fds[i];
        struct stat st;
        if (have_out && fstat(fds[i], &st) == 0 && st.st_dev == ost.st_dev && st.st_ino == ost.st_ino) {
            // the output file is also an input: copy it first (like GNU)
            TmpWriter tw;
            char b[1 << 16];
            ssize_t r;
            while ((r = read_fd(fds[i], m.name.c_str(), b, sizeof b)) > 0) tw.write(b, (size_t)r);
            if (fds[i] != STDIN_FILENO) close(fds[i]);
            m.is_tmp = true;
            m.tmp = tw.finish();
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
