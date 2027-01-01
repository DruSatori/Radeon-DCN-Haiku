/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-test stand-in for Haiku's <KernelExport.h> and the kernel parts of <OS.h>, <Drivers.h> and <Errors.h>
 * that gpu3d_dev.c uses (values of Haiku's headers). tests/host_gpu3d_dev.c defines the functions it reaches.
 */
#ifndef RDCN_HOST_KERNEL_EXPORT_H
#define RDCN_HOST_KERNEL_EXPORT_H
#include <sys/types.h>

#include "OS.h"
#include "dcn_backend.h"

typedef int32 sem_id;
typedef int32 team_id;
typedef int32 thread_id;
typedef uintptr_t addr_t;
typedef uint64 phys_addr_t;

#define B_NAME_NOT_FOUND	(INT32_MIN + 7)
#define B_INTERRUPTED		(INT32_MIN + 10)
#define B_WOULD_BLOCK		(INT32_MIN + 11)
#define B_DEV_INVALID_IOCTL	(INT32_MIN + 0xa000)

#define B_OS_NAME_LENGTH	32
#define B_PAGE_SIZE		4096
#define B_INFINITE_TIMEOUT	INT64_MAX
#define B_SYSTEM_TEAM		1
#define B_NORMAL_PRIORITY	10
enum { B_CAN_INTERRUPT = 1, B_DO_NOT_RESCHEDULE = 2, B_RELATIVE_TIMEOUT = 8, B_ABSOLUTE_TIMEOUT = 16 };
enum { B_ANY_ADDRESS = 0, B_EXACT_ADDRESS = 1, B_ANY_KERNEL_ADDRESS = 4 };
enum { B_FULL_LOCK = 2 };
enum { B_READ_AREA = 1, B_WRITE_AREA = 2, B_KERNEL_READ_AREA = 16, B_KERNEL_WRITE_AREA = 32, B_CLONEABLE_AREA = 256 };
#define B_UNCACHED_MEMORY		0x10000000
#define B_WRITE_COMBINING_MEMORY	0x20000000

typedef struct {
	size_t size;
	uint32 lock, protection;
	team_id team;
} area_info;
typedef struct {
	phys_addr_t address, size;
} physical_entry;
typedef struct {
	uint64 max_pages;
} system_info;
typedef struct {
	status_t (*open)(const char* name, uint32 flags, void** cookie);
	status_t (*close)(void* cookie);
	status_t (*free)(void* cookie);
	status_t (*control)(void* cookie, uint32 op, void* data, size_t len);
	status_t (*read)(void* cookie, off_t position, void* data, size_t* len);
	status_t (*write)(void* cookie, off_t position, const void* data, size_t* len);
	void *select, *deselect, *read_pages, *write_pages;
} device_hooks;

sem_id create_sem(int32 count, const char* name);
status_t delete_sem(sem_id sem);
status_t acquire_sem(sem_id sem);
status_t acquire_sem_etc(sem_id sem, int32 count, uint32 flags, bigtime_t timeout);
status_t release_sem(sem_id sem);
status_t release_sem_etc(sem_id sem, int32 count, uint32 flags);
int32 atomic_add(int32* value, int32 add);
int32 atomic_get(int32* value);
void atomic_set(int32* value, int32 to);
int32 atomic_test_and_set(int32* value, int32 to, int32 from);
bigtime_t system_time(void);
status_t snooze(bigtime_t us);
thread_id spawn_kernel_thread(int32 (*fn)(void*), const char* name, int32 priority, void* arg);
status_t resume_thread(thread_id thread);
status_t wait_for_thread(thread_id thread, status_t* result);
status_t get_system_info(system_info* info);
area_id create_area(const char* name, void** address, uint32 spec, size_t size, uint32 lock, uint32 protection);
status_t delete_area(area_id area);
status_t get_area_info(area_id area, area_info* info);
area_id map_physical_memory(const char* name, phys_addr_t physical, size_t size, uint32 flags, uint32 protection,
	void** address);
status_t get_memory_map(const void* address, size_t size, physical_entry* table, int32 count);
status_t lock_memory_etc(team_id team, void* address, size_t size, uint32 flags);
status_t unlock_memory_etc(team_id team, void* address, size_t size, uint32 flags);
status_t user_memcpy(void* to, const void* from, size_t size);
#endif
