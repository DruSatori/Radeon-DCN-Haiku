# Haiku makefile-engine build: `make` (output in objects.*/radeon_dcn_p1b)
NAME = radeon_dcn_p1b
TYPE = DRIVER
SRCS = radeon_dcn_p1b.c
DRIVER_PATH = misc
WARNINGS = ALL
# kernel code: no red zone, no SSE/MMX (same flags as driver/p0, driver/p1a)
COMPILER_FLAGS = -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-avx
OPTIMIZE = SOME
DEVEL_DIRECTORY ?= /boot/system/develop
# boot_item.h, frame_buffer_console.h (get_boot_item, FRAME_BUFFER_BOOT_INFO)
SYSTEM_INCLUDE_PATHS = $(DEVEL_DIRECTORY)/headers/private/kernel
include $(DEVEL_DIRECTORY)/etc/makefile-engine
