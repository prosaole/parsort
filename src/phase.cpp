// phase.cpp - see phase.hpp.
#include "phase.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sys/resource.h>

namespace parsort {

int g_verbose = 0;

struct Rec {
    std::string name;
    int depth;
    double w0, c0, wall = -1, cpu = 0;
    long f0, minflt = 0;
    bool leaf = true;
    std::string threads{};   // VERBOSE=2 per-thread summary
};
static std::vector<Rec> recs;
static std::vector<int> stack_;

double now_wall() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
double now_cpu() {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
}
long now_minflt() {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_minflt;
}

void phase_init() {
    const char* v = getenv("PARSORT_VERBOSE");
    g_verbose = v ? atoi(v) : 0;
    if (v && !g_verbose) g_verbose = 1;
    recs.clear();
    stack_.clear();
    if (g_verbose) {
        // root phase "total": opened here, closed by phase_report()
        recs.push_back(Rec{"total", 0, now_wall(), now_cpu(), -1, 0, now_minflt()});
        stack_.push_back(0);
    }
}

PhaseScope::PhaseScope(const char* name) : idx_(-1) {
    if (!g_verbose) return;
    int depth = (int)stack_.size();
    if (!stack_.empty()) recs[stack_.back()].leaf = false;
    recs.push_back(Rec{name, depth, now_wall(), now_cpu(), -1, 0, now_minflt()});
    idx_ = (int)recs.size() - 1;
    stack_.push_back(idx_);
}

void PhaseScope::end() {
    if (idx_ < 0) return;
    Rec& r = recs[idx_];
    r.wall = now_wall() - r.w0;
    r.cpu = now_cpu() - r.c0;
    r.minflt = now_minflt() - r.f0;
    while (!stack_.empty() && stack_.back() != idx_) stack_.pop_back();
    if (!stack_.empty()) stack_.pop_back();
    idx_ = -1;
}

PhaseScope::~PhaseScope() { end(); }

void phase_add(const char* name, double wall, double cpu, long minflt) {
    if (!g_verbose) return;
    if (cpu >= 0 && !stack_.empty()) recs[stack_.back()].leaf = false;
    Rec r{name, (int)stack_.size(), 0, 0, wall, cpu, 0};
    r.minflt = minflt;
    recs.push_back(r);
}

void phase_threads(const char* name, const std::vector<double>& t) {
    if (g_verbose < 2 || t.empty()) return;
    double mn = t[0], mx = t[0], sum = 0;
    for (double x : t) { mn = std::min(mn, x); mx = std::max(mx, x); sum += x; }
    char buf[256];
    snprintf(buf, sizeof buf, "threads=%zu min=%.3f avg=%.3f max=%.3f imbalance=%.2f",
             t.size(), mn, sum / t.size(), mx, mx > 0 ? mx / (sum / t.size()) : 0.0);
    // attach to the most recent phase with that name, else add a pseudo phase
    for (size_t i = recs.size(); i-- > 0;)
        if (recs[i].name == name) { recs[i].threads = buf; return; }
    Rec r{std::string(name) + " (threads)", (int)stack_.size(), 0, 0, 0, 0, 0};
    r.threads = buf;
    recs.push_back(r);
}

void phase_report() {
    if (!g_verbose || recs.empty()) return;
    Rec& root = recs[0];
    if (root.wall < 0) {
        root.wall = now_wall() - root.w0;
        root.cpu = now_cpu() - root.c0;
        root.minflt = now_minflt() - root.f0;
    }
    for (Rec& r : recs)   // phases still open (exit from inside): close now
        if (r.wall < 0) { r.wall = now_wall() - r.w0; r.cpu = now_cpu() - r.c0; r.minflt = now_minflt() - r.f0; }
    double serial = 0, top = 0;
    fprintf(stderr, "parsort: phase tree (wall s, cpu s, parallelism=cpu/wall, minor faults)\n");
    for (const Rec& r : recs) {
        if (r.cpu < 0) {   // informational sub-measurement (time sums; not in serial_wall)
            fprintf(stderr, "parsort: %*s%-*s time=%8.4f%s%s\n", 2 * r.depth, "", 30 - 2 * r.depth,
                    r.name.c_str(), r.wall, r.threads.empty() ? "" : "  ", r.threads.c_str());
            continue;
        }
        double par = r.wall > 1e-9 ? r.cpu / r.wall : 0;
        fprintf(stderr, "parsort: %*s%-*s wall=%8.4f cpu=%8.4f par=%5.2f minflt=%ld%s%s\n",
                2 * r.depth, "", 30 - 2 * r.depth, r.name.c_str(), r.wall, r.cpu, par, r.minflt,
                r.threads.empty() ? "" : "  ", r.threads.c_str());
        if (r.depth == 1) top += r.wall;
        if (r.depth >= 1 && r.leaf && r.wall > 0 && par < 1.5) serial += r.wall;
    }
    fprintf(stderr, "parsort: serial_wall=%.4f unaccounted=%.4f total=%.4f cpu=%.4f minflt=%ld\n",
            serial, root.wall - top, root.wall, root.cpu, root.minflt);
}

} // namespace parsort
