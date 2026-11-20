# Haiku makefile-engine build: `make` (output in objects.*/amdgpu_p0)
NAME = amdgpu_p0
TYPE = DRIVER
SRCS = amdgpu_p0.c
DRIVER_PATH = misc
WARNINGS = ALL
# kernel code: no red zone, no SSE/MMX (the kernel does not save FPU state)
COMPILER_FLAGS = -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-avx
OPTIMIZE = SOME
DEVEL_DIRECTORY ?= /boot/system/develop
include $(DEVEL_DIRECTORY)/etc/makefile-engine
