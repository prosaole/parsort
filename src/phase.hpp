// phase.hpp - phase instrumentation for PARSORT_VERBOSE.
//
// PARSORT_VERBOSE=1 prints, at exit, a tree of all phases from main() to exit
// with wall time, CPU time (user+sys of the whole process), effective
// parallelism (cpu/wall; ~1 = serial) and minor page faults, followed by
//   serial_wall  = sum of leaf phases with parallelism < 1.5
//   unaccounted  = total wall - sum of the top-level phases
// PARSORT_VERBOSE=2 additionally prints per-thread times of parallel loops
// (load imbalance).
#pragma once
#include <string>
#include <vector>

namespace parsort {

extern int g_verbose;

void phase_init();                     // call first in main()

class PhaseScope {
public:
    explicit PhaseScope(const char* name);
    ~PhaseScope();
    void end();                        // end early
private:
    int idx_;
};

// Add a finished child phase with given wall/cpu (accumulated pieces).
// cpu < 0: informational time sum (shown, not part of serial_wall).
void phase_add(const char* name, double wall, double cpu, long minflt);

// Per-thread wall times of a parallel loop (shown with PARSORT_VERBOSE=2).
void phase_threads(const char* name, const std::vector<double>& per_thread);

// Snapshot helpers
double now_wall();
double now_cpu();
long now_minflt();

// Print the report (if enabled) to stderr.
void phase_report();

} // namespace parsort
