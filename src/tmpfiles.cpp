// tmpfiles.cpp - see tmpfiles.hpp.
#include "tmpfiles.hpp"
#include "options.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/wait.h>
#include <unistd.h>

namespace parsort {

static std::vector<std::string> g_dirs;
static const char* g_compress = nullptr;
static size_t g_next_dir = 0;
static std::mutex g_mtx;

// Registry readable from a signal handler: fixed array of malloc'd C strings.
static const size_t MAX_TMP = 1u << 20;
static char** g_paths = nullptr;          // slot = nullptr when removed
static std::atomic<size_t> g_npaths{0};
static const size_t MAX_CHILD = 4096;
static pid_t g_children[MAX_CHILD];
static std::atomic<size_t> g_nchildren{0};

static void unlink_all() {
    size_t n = g_npaths.load();
    for (size_t i = 0; i < n; ++i)
        if (g_paths[i]) unlink(g_paths[i]);
}

static void sighandler(int sig) {
    size_t nc = g_nchildren.load();
    for (size_t i = 0; i < nc; ++i)
        if (g_children[i] > 0) kill(g_children[i], SIGTERM);
    unlink_all();
    signal(sig, SIG_DFL);
    raise(sig);
}

void tmp_cleanup() {
    size_t nc = std::min(g_nchildren.load(), MAX_CHILD);
    for (size_t i = 0; i < nc; ++i)
        if (g_children[i] > 0) { kill(g_children[i], SIGTERM); waitpid(g_children[i], nullptr, 0); g_children[i] = 0; }
    unlink_all();
    size_t n = g_npaths.load();
    for (size_t i = 0; i < n; ++i) { free(g_paths[i]); g_paths[i] = nullptr; }
    g_npaths = 0;
}

void tmp_init(const std::vector<std::string>& dirs, const char* compress_program) {
    g_dirs = dirs;
    g_compress = compress_program;
    if (!g_paths) g_paths = (char**)calloc(MAX_TMP, sizeof(char*));
    static bool installed = false;
    if (installed) return;
    installed = true;
    // GNU sort's term_sig set; SIGPIPE too: clean up, then die by the signal as before
    const int sigs[] = {SIGALRM, SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGIO, SIGPROF, SIGVTALRM, SIGXCPU, SIGXFSZ};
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

static std::string create_tmp(int& fd) {
    std::lock_guard<std::mutex> lk(g_mtx);
    for (size_t attempt = 0; attempt < g_dirs.size(); ++attempt) {
        const std::string& dir = g_dirs[g_next_dir++ % g_dirs.size()];
        std::string tmpl = dir + (dir.empty() || dir.back() != '/' ? "/" : "") + "parsortXXXXXX";
        std::vector<char> b(tmpl.begin(), tmpl.end());
        b.push_back('\0');
        // block signals while registering so that the handler sees every file
        sigset_t all, old;
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, &old);
        fd = mkostemp(b.data(), O_CLOEXEC);
        if (fd >= 0) {
            size_t i = g_npaths.load();
            if (i < MAX_TMP) { g_paths[i] = strdup(b.data()); g_npaths = i + 1; }
        }
        pthread_sigmask(SIG_SETMASK, &old, nullptr);
        if (fd >= 0) return std::string(b.data());
        if (attempt + 1 == g_dirs.size())
            die("cannot create temporary file in '%s': %s", dir.c_str(), strerror(errno));
    }
    die("no temporary directory");
}

void tmp_remove(const TmpFile& f) {
    std::lock_guard<std::mutex> lk(g_mtx);
    unlink(f.path.c_str());
    size_t n = g_npaths.load();
    for (size_t i = n; i-- > 0;)
        if (g_paths[i] && f.path == g_paths[i]) { free(g_paths[i]); g_paths[i] = nullptr; break; }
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

TmpWriter::TmpWriter() {
    int fd;
    f_.path = create_tmp(fd);
    fd_ = fd;
    if (g_compress) {
        int p[2];
        if (pipe2(p, O_CLOEXEC) == 0) {
            pid_t pid = spawn(p[0], fd, false);
            if (pid > 0) {
                close(p[0]);
                close(fd);
                fd_ = p[1];
                pid_ = pid;
                f_.compressed = true;
#ifdef F_SETPIPE_SZ
                fcntl(fd_, F_SETPIPE_SZ, 1 << 20);
#endif
            } else {          // fork failed: write uncompressed, like GNU
                close(p[0]); close(p[1]);
            }
        }
    }
    buf_.reserve(1 << 20);
}

TmpWriter::~TmpWriter() {
    if (fd_ >= 0) close(fd_);
}

void TmpWriter::flush() {
    const char* p = buf_.data();
    size_t n = buf_.size();
    while (n) {
        ssize_t w = ::write(fd_, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EPIPE && f_.compressed) {   // compressor died: like GNU
                signal(SIGPIPE, SIG_DFL);
                raise(SIGPIPE);
            }
            die("write failed: %s: %s", f_.path.c_str(), strerror(errno));
        }
        p += w; n -= (size_t)w;
    }
    buf_.clear();
}

void TmpWriter::write(const char* p, size_t n) {
    f_.bytes += n;
    if (buf_.size() + n > buf_.capacity()) flush();
    if (n > buf_.capacity()) {
        buf_.assign(p, p + n);
        flush();
        return;
    }
    buf_.insert(buf_.end(), p, p + n);
}

void TmpWriter::write_line(const char* p, size_t n) {
    write(p, n);
    char e = g_cfg.eolchar;
    write(&e, 1);
    f_.lines++;
}

TmpFile TmpWriter::finish() {
    flush();
    if (close(fd_) != 0) die("close failed: %s: %s", f_.path.c_str(), strerror(errno));
    fd_ = -1;
    if (pid_ > 0) reap(pid_, false);
    pid_ = -1;
    return f_;
}

TmpReader::TmpReader(const TmpFile& f) : f_(f) {
    int fd = open(f.path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) die("cannot read: %s: %s", f.path.c_str(), strerror(errno));
    fd_ = fd;
    if (f.compressed) {
        int p[2];
        if (pipe2(p, O_CLOEXEC) != 0) die("pipe failed: %s", strerror(errno));
        pid_t pid = spawn(fd, p[1], true);
        if (pid < 0) die("couldn't create process for '%s -d': %s", g_compress, strerror(errno));
        close(fd);
        close(p[1]);
        fd_ = p[0];
        pid_ = pid;
    }
}

TmpReader::~TmpReader() {
    if (fd_ >= 0) close(fd_);
    if (pid_ > 0) {   // abandoned early: do not leave the child behind
        kill(pid_, SIGTERM);
        int st;
        waitpid(pid_, &st, 0);
        forget_child(pid_);
    }
}

ssize_t TmpReader::read(char* p, size_t n) {
    for (;;) {
        ssize_t r = ::read(fd_, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) die("read failed: %s: %s", f_.path.c_str(), strerror(errno));
        return r;
    }
}

void TmpReader::finish() {
    if (fd_ >= 0) close(fd_);
    fd_ = -1;
    if (pid_ > 0) reap(pid_, true);
    pid_ = -1;
}

} // namespace parsort
