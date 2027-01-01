/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Stand-in for Mesa's util/u_sync_provider.h in tests/host_mesa_sync.c: the calls ac_haiku_sync.c fills in, with the
 * signatures of Mesa 26.3.1.
 */
#ifndef RDCN_HOST_U_SYNC_PROVIDER_H
#define RDCN_HOST_U_SYNC_PROVIDER_H
#include <stdint.h>
struct util_sync_provider {
	int (*create)(struct util_sync_provider* p, uint32_t flags, uint32_t* handle);
	int (*destroy)(struct util_sync_provider* p, uint32_t handle);
	int (*wait)(struct util_sync_provider* p, uint32_t* handles, unsigned num_handles, int64_t timeout_nsec,
		unsigned flags, uint32_t* first_signaled);
	int (*reset)(struct util_sync_provider* p, const uint32_t* handles, uint32_t handle_count);
	int (*signal)(struct util_sync_provider* p, const uint32_t* handles, uint32_t handle_count);
	int (*timeline_signal)(struct util_sync_provider* p, const uint32_t* handles, uint64_t* points,
		uint32_t handle_count);
	int (*timeline_wait)(struct util_sync_provider* p, uint32_t* handles, uint64_t* points, unsigned num_handles,
		int64_t timeout_nsec, unsigned flags, uint32_t* first_signaled);
	int (*query)(struct util_sync_provider* p, uint32_t* handles, uint64_t* points, uint32_t handle_count,
		uint32_t flags);
	int (*transfer)(struct util_sync_provider* p, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
		uint64_t src_point, uint32_t flags);
	void (*finalize)(struct util_sync_provider* p);
	struct util_sync_provider* (*clone)(struct util_sync_provider* p);
};
#endif
