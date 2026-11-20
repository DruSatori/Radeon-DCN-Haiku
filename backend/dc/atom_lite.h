/* Copyright 2026 Druware. Distributed under the terms of the MIT License. */
#ifndef HDCN_ATOM_LITE_H
#define HDCN_ATOM_LITE_H

struct atom_context;

/* context over a VBIOS image (not copied); NULL if it is not an ATOM ROM */
struct atom_context *atom_lite_create(const void *bios, uint32_t size);
void atom_lite_destroy(struct atom_context *ctx);
uint32_t atom_lite_exec_count(void);

#endif
