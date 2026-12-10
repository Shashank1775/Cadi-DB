// Command cadicont runs the CadiCont HTTP key-value server.
//
// Configuration comes from flags; each flag defaults to the value of its
// environment variable when that variable is set, and to a built-in default
// otherwise. Run "cadicont -h" for the full list.

#include <csignal>
#include <cstdlib>
#include <iostream>

#include "tools/cadicont/app.h"

namespace {

volatile std::sig_atomic_t g_signals = 0;

void OnSignal(int) {
  g_signals = g_signals + 1;
  // After the first signal, restore the default handlers so a second SIGINT or
  // SIGTERM terminates the process immediately instead of waiting for the
  // graceful shutdown to finish.
  std::signal(SIGINT, SIG_DFL);
  std::signal(SIGTERM, SIG_DFL);
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);
  std::vector<std::string> args(argv + 1, argv + argc);
  auto getenv = [](const std::string& name) {
    const char* v = std::getenv(name.c_str());
    return std::string(v ? v : "");
  };
  return cadicont::RealMain(args, getenv, std::cout, std::cerr, [] { return g_signals > 0; });
}
