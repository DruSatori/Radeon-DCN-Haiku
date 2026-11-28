/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Fallback <stdint.h> for the DC world. A cross build finds gcc's own
 * stdint.h first (-I gcc_include precedes shim/include); Haiku's native gcc
 * ships none, and Haiku's posix headers are off limits here (two-world rule).
 * Types only, from gcc's predefines (as stdint-gcc.h); the limits are in
 * hdcn_linux.h.
 */
#ifndef HDCN_STDINT_H
#define HDCN_STDINT_H

typedef __INT8_TYPE__ int8_t;
typedef __INT16_TYPE__ int16_t;
typedef __INT32_TYPE__ int32_t;
typedef __INT64_TYPE__ int64_t;
typedef __UINT8_TYPE__ uint8_t;
typedef __UINT16_TYPE__ uint16_t;
typedef __UINT32_TYPE__ uint32_t;
typedef __UINT64_TYPE__ uint64_t;
typedef __INTPTR_TYPE__ intptr_t;
typedef __UINTPTR_TYPE__ uintptr_t;
typedef __INTMAX_TYPE__ intmax_t;
typedef __UINTMAX_TYPE__ uintmax_t;

#endif
