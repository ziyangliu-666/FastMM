// fastmm-sentinel: cancels a session's orders when its lease runs out (fastmm::cli::sentinel,
// src/live/sentinel_cli.cpp).
#include "fastmm/cli/sentinel.hpp"

int main(int argc, char** argv) {
  return fastmm::cli::sentinel(argc, argv);
}
