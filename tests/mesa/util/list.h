/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Stand-in for Mesa's util/list.h in tests/host_mesa_sync.c.
 */
#ifndef RDCN_HOST_LIST_H
#define RDCN_HOST_LIST_H
struct list_head {
	struct list_head *prev, *next;
};
#endif
