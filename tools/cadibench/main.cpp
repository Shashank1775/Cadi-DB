// Command cadibench benchmarks the CadiCont engine, HTTP server and bloom filters.
//
// Usage:
//
//	cadibench [engine|http|bloom|all] [flags]

#include <csignal>
#include <iostream>

#include "tools/cadibench/bench.h"

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  return cadibench::Main(std::vector<std::string>(argv + 1, argv + argc), std::cout, std::cerr);
}
