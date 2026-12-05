/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-test stand-in for Haiku's <OS.h>: only what include/gpu3d.h uses (the Haiku scalar
 * types, as dcn_backend.h restates them, and area_id) and the status codes the SUBMIT validator
 * returns that dcn_backend.h does not restate (values of Haiku's headers/os/support/Errors.h).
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
#ifndef B_CANCELED
#define B_CANCELED	(INT32_MIN + 12)		/* B_GENERAL_ERROR_BASE + 12 */
#endif
#ifndef B_BAD_ADDRESS
#define B_BAD_ADDRESS	(INT32_MIN + 0x1000 + 0x301)	/* B_OS_ERROR_BASE + 0x301 */
#endif
#endif
