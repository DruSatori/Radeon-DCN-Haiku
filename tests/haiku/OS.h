/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-test stand-in for Haiku's <OS.h>: only what include/gpu3d.h uses (the Haiku scalar
 * types, as dcn_backend.h restates them, and area_id).
 */
#ifndef RDCN_HOST_OS_H
#define RDCN_HOST_OS_H
#include <stdint.h>
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t int64;
typedef uint64_t uint64;
typedef int32 area_id;
#endif
