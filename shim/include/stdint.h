/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Fallback <stdint.h> for the DC world. A cross build finds gcc's own
 * stdint.h first (-I gcc_include precedes shim/include), which hdcn_linux.h
 * disarms via _GCC_STDINT_H; Haiku's native gcc ships none, and Haiku's
 * posix headers are off limits here (two-world rule). The types and limits
 * are hdcn_linux.h's (Linux int-ll64: uint64_t is u64).
 */
#include "hdcn_linux.h"
