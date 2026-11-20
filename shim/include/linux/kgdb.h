/* Copyright 2026 Druware. Distributed under the terms of the MIT License. */
/* Shim stand-in (plan P1c 4.1): everything DC needs from here is in hdcn_linux.h. */
#include <hdcn_linux.h>
/* dc_breakpoint() under CONFIG_DEBUG_KERNEL_DC only; never set here */
#define kgdb_breakpoint() do { } while (0)
