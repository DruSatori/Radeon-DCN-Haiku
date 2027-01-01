/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-test stand-in for Haiku's <PCI.h>: the pci_info fields gpu3d_dev.c reads.
 */
#ifndef RDCN_HOST_PCI_H
#define RDCN_HOST_PCI_H
#include "OS.h"
typedef struct {
	uint16 vendor_id, device_id;
	uint8 bus, device, function, revision;
} pci_info;
#endif
