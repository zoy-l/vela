#pragma once
#include <benchmark/benchmark.h>
#include "benchmarks/production/contract.h"
namespace vela::benchmarks::production {
void RunArrays(benchmark::State& state, const Case& problem, const Options& options);
}
