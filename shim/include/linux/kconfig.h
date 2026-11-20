/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Force-included into every DC translation unit, as Linux's Kbuild does
 * with its own kconfig.h. No CONFIG_ option is "enabled" through these
 * macros; the few DC needs are passed with -D on the command line
 * (meson.build dc_defs) and tested with #ifdef by DC.
 */
#ifndef HDCN_LINUX_KCONFIG_H
#define HDCN_LINUX_KCONFIG_H

#define IS_ENABLED(option) 0
#define IS_BUILTIN(option) 0
#define IS_MODULE(option) 0
#define IS_REACHABLE(option) 0

#endif
