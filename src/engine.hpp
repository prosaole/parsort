// engine.hpp - choose and run the sort engine (see engine.cpp).
#pragma once
#include "io.hpp"
namespace parsort {
// Sort in.lines in GNU order using P threads; returns the engine name used.
const char* sort_lines(InputData& in, int P);
}
