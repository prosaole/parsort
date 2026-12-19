// tmpfiles.cpp - see tmpfiles.hpp.
#include "tmpfiles.hpp"
#include "options.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace parsort {

static std::vector<std::string> g_dirs;
static const char* g_compress = nullptr;
static size_t g_next_dir = 0;
static std::mutex g_mtx;
static std::atomic<int> g_open{0};

// The only name a signal handler may have to remove: the file between
// mkstemp() and unlink() (signals are blocked in that window anyway).
static char g_window_path[PATH_MAX];
static const size_t MAX_CHILD = 4096;
static pid_t g_children[MAX_CHILD];
static std::atomic<size_t> g_nchildren{0};

static void kill_children(bool wait_them) {
    size_t nc = std::min(g_nchildren.load(), MAX_CHILD);
    for (size_t i = 0; i < nc; ++i)
        if (g_children[i] > 0) {
            kill(g_children[i], SIGTERM);
            if (wait_them) waitpid(g_children[i], nullptr, 0);
            g_children[i] = 0;
        }
}

static void sighandler(int sig) {
    kill_children(false);
    if (g_window_path[0]) unlink(g_window_path);
    signal(sig, SIG_DFL);
    raise(sig);
}

void tmp_cleanup() { kill_children(true); }
bool tmp_compressing() { return g_compress != nullptr; }
int TmpStore::open_count() { return g_open.load(); }

void tmp_init(const std::vector<std::string>& dirs, const char* compress_program) {
    g_dirs = dirs;
    g_compress = compress_program;
    static bool installed = false;
    if (installed) return;
    installed = true;
    // GNU sort's term_sig set plus SIGPIPE: kill compressor children, then die
    // by the same signal.
    const int sigs[] = {SIGALRM, SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGIO, SIGPROF,
                        SIGVTALRM, SIGXCPU, SIGXFSZ};
    for (int s : sigs) {
        struct sigaction act;
        sigaction(s, nullptr, &act);
        if (act.sa_handler == SIG_IGN) continue;
        memset(&act, 0, sizeof act);
        act.sa_handler = sighandler;
        sigaction(s, &act, nullptr);
    }
    atexit(tmp_cleanup);
}

static void add_child(pid_t pid) {
    size_t i = g_nchildren.fetch_add(1);
    if (i < MAX_CHILD) g_children[i] = pid;
}

static void forget_child(pid_t pid) {
    size_t n = std::min(g_nchildren.load(), MAX_CHILD);
    for (size_t i = 0; i < n; ++i)
        if (g_children[i] == pid) g_children[i] = 0;
}

// Start PROG [-d] with the given stdin/stdout.  Returns pid, or -1 if fork failed.
static pid_t spawn(int in, int out, bool decompress) {
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        if (in != STDIN_FILENO) { dup2(in, STDIN_FILENO); close(in); }
        if (out != STDOUT_FILENO) { dup2(out, STDOUT_FILENO); close(out); }
        if (decompress) execlp(g_compress, g_compress, "-d", (char*)nullptr);
        else execlp(g_compress, g_compress, (char*)nullptr);
        fprintf(stderr, "couldn't execute compress program%s: errno %d\n",
                decompress ? " (with -d)" : "", errno);
        _exit(2);
    }
    if (pid > 0) add_child(pid);
    return pid;
}

static void reap(pid_t pid, bool decompress) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    forget_child(pid);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
        die("'%s'%s terminated abnormally", g_compress, decompress ? " [-d]" : "");
}

[[noreturn]] static void die_by_sigpipe() {
    kill_children(true);
    signal(SIGPIPE, SIG_DFL);
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGPIPE);
    pthread_sigmask(SIG_UNBLOCK, &ss, nullptr);
    raise(SIGPIPE);
    _exit(128 + SIGPIPE);
}

static void write_all_fd(int fd, const char* p, size_t n, bool to_compressor) {
    while (n) {
        ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EPIPE && to_compressor) die_by_sigpipe();   // compressor died (like GNU)
            die("write failed: temporary file: %s", strerror(errno));
        }
        p += w; n -= (size_t)w;
    }
}

TmpStore::TmpStore() {
    std::lock_guard<std::mutex> lk(g_mtx);
    for (size_t attempt = 0; attempt < g_dirs.size(); ++attempt) {
        dir_ = g_dirs[g_next_dir++ % g_dirs.size()];
        std::string tmpl = dir_ + (dir_.empty() || dir_.back() != '/' ? "/" : "") + "parsortXXXXXX";
        if (tmpl.size() >= sizeof g_window_path) die("temporary directory name too long");
        sigset_t all, old;
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, &old);
        strcpy(g_window_path, tmpl.c_str());
        wfd_ = mkostemp(g_window_path, O_CLOEXEC);
        int err = errno;
        if (wfd_ >= 0) {
            rfd_ = open(g_window_path, O_RDONLY | O_CLOEXEC);
            err = errno;
            unlink(g_window_path);
        }
        g_window_path[0] = '\0';
        pthread_sigmask(SIG_SETMASK, &old, nullptr);
        if (wfd_ >= 0 && rfd_ >= 0) { g_open++; break; }
        if (wfd_ >= 0) { close(wfd_); wfd_ = -1; }
        if (attempt + 1 == g_dirs.size())
            die("cannot create temporary file in '%s': %s", dir_.c_str(), strerror(err));
    }
    buf_.reserve(1 << 20);
}

TmpStore::~TmpStore() {
    if (reading_) end_read();
    if (wfd_ >= 0) close(wfd_);
    if (rfd_ >= 0) { close(rfd_); g_open--; }
}

void TmpStore::begin_piece() {
    cur_ = Piece();
    writing_ = true;
    wout_ = wfd_;
    wpid_ = -1;
    struct stat st;
    wstart_ = fstat(wfd_, &st) == 0 ? (size_t)st.st_size : 0;
    if (g_compress) {
        int p[2];
        if (pipe2(p, O_CLOEXEC) == 0) {
            pid_t pid = spawn(p[0], wfd_, false);
            if (pid > 0) {
                close(p[0]);
                wout_ = p[1];
                wpid_ = pid;
                cur_.compressed = true;
#ifdef F_SETPIPE_SZ
                fcntl(wout_, F_SETPIPE_SZ, 1 << 20);
#endif
            } else {          // fork failed: write this piece uncompressed, like GNU
                close(p[0]); close(p[1]);
            }
        }
    }
}

void TmpStore::flush() {
    write_all_fd(wout_, buf_.data(), buf_.size(), cur_.compressed);
    buf_.clear();
}

void TmpStore::write(const char* p, size_t n) {
    cur_.bytes += n;
    if (buf_.size() + n > buf_.capacity()) flush();
    if (n > buf_.capacity()) { write_all_fd(wout_, p, n, cur_.compressed); return; }
    buf_.insert(buf_.end(), p, p + n);
}

void TmpStore::write_line(const char* p, size_t n) {
    write(p, n);
    char e = g_cfg.eolchar;
    write(&e, 1);
    cur_.lines++;
}

Piece TmpStore::end_piece() {
    flush();
    if (wpid_ > 0) {
        close(wout_);
        reap(wpid_, false);
        wpid_ = -1;
    }
    wout_ = -1;
    struct stat st;
    size_t end = fstat(wfd_, &st) == 0 ? (size_t)st.st_size : 0;
    cur_.stored = end - wstart_;
    if (!cur_.compressed) cur_.stored = cur_.bytes;
    writing_ = false;
    return cur_;
}

void TmpStore::finish_writing() {
    if (wfd_ >= 0 && close(wfd_) != 0) die("close failed: temporary file: %s", strerror(errno));
    wfd_ = -1;
}

// Feeds exactly N bytes from the store's read descriptor to the decompressor.
struct TmpStore::Feeder {
    std::thread th;
    int err = 0;
};

void TmpStore::begin_read(const Piece& p) {
    rp_ = p;
    reading_ = true;
    if (!p.compressed) { rleft_ = p.bytes; return; }
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) != 0 || pipe2(out, O_CLOEXEC) != 0) die("pipe failed: %s", strerror(errno));
    pid_t pid = spawn(in[0], out[1], true);
    if (pid < 0) die("couldn't create process for '%s -d': %s", g_compress, strerror(errno));
    close(in[0]);
    close(out[1]);
    rin_ = out[0];
    rpid_ = pid;
    feeder_ = std::make_unique<Feeder>();
    int rfd = rfd_, wfd = in[1];
    size_t n = p.stored;
    Feeder* f = feeder_.get();
    f->th = std::thread([rfd, wfd, n, f]() {
        // SIGPIPE must not kill us if the decompressor exits early
        sigset_t ss;
        sigemptyset(&ss);
        sigaddset(&ss, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &ss, nullptr);
        std::vector<char> b(1 << 16);
        size_t left = n;
        bool sink_ok = true;
        while (left) {
            ssize_t r = ::read(rfd, b.data(), std::min(left, b.size()));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { f->err = r < 0 ? errno : EIO; break; }
            left -= (size_t)r;
            // keep reading our own file even if the decompressor stopped, so
            // that the next piece starts at the right position
            const char* q = b.data();
            size_t m = (size_t)r;
            while (sink_ok && m) {
                ssize_t w = ::write(wfd, q, m);
                if (w < 0 && errno == EINTR) continue;
                if (w < 0) { sink_ok = false; break; }
                q += w; m -= (size_t)w;
            }
        }
        close(wfd);
    });
}

ssize_t TmpStore::read(char* p, size_t n) {
    if (!rp_.compressed) {
        if (rleft_ == 0) return 0;
        for (;;) {
            ssize_t r = ::read(rfd_, p, std::min(n, rleft_));
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) die("read failed: temporary file: %s", strerror(errno));
            if (r == 0) die("read failed: temporary file: unexpected end");
            rleft_ -= (size_t)r;
            return r;
        }
    }
    for (;;) {
        ssize_t r = ::read(rin_, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) die("read failed: decompressor: %s", strerror(errno));
        return r;
    }
}

void TmpStore::end_read() {
    if (!reading_) return;
    reading_ = false;
    if (!rp_.compressed) {
        // skip what the caller did not consume (sequential read, no seek)
        char b[1 << 16];
        while (rleft_) {
            ssize_t r = ::read(rfd_, b, std::min(rleft_, sizeof b));
            if (r <= 0) break;
            rleft_ -= (size_t)r;
        }
        return;
    }
    // drain the decompressor, then reap it
    char b[1 << 16];
    while (::read(rin_, b, sizeof b) > 0) {}
    close(rin_);
    rin_ = -1;
    if (feeder_) {
        feeder_->th.join();
        int e = feeder_->err;
        feeder_.reset();
        if (e) die("read failed: temporary file: %s", strerror(e));
    }
    reap(rpid_, true);
    rpid_ = -1;
}

} // namespace parsort
