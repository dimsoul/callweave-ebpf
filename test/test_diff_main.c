// SPDX-License-Identifier: MIT
/* Standalone entry point for sanitizers; no BPF build or privileges required. */
#include "diff/diff.h"
int main(int argc, char **argv) { return cw_diff_main(argc, argv); }
