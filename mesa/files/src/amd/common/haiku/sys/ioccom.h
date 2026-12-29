/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * Haiku has no <sys/ioccom.h>; Mesa's drm-uapi/drm.h includes it on every non-Linux system for the
 * _IO* request encoders. Only the encoding is needed (the values name DRM requests, which Haiku never
 * issues), so this is the BSD layout.
 */
#ifndef AC_HAIKU_SYS_IOCCOM_H
#define AC_HAIKU_SYS_IOCCOM_H

#define IOCPARM_MASK	0x1fff
#define IOC_VOID	0x20000000ul
#define IOC_OUT		0x40000000ul
#define IOC_IN		0x80000000ul
#define IOC_INOUT	(IOC_IN | IOC_OUT)

#define _IOC(inout, group, num, len) \
	((unsigned long)((inout) | (((len) & IOCPARM_MASK) << 16) | ((group) << 8) | (num)))
#define _IO(g, n)	_IOC(IOC_VOID, (g), (n), 0)
#define _IOR(g, n, t)	_IOC(IOC_OUT, (g), (n), sizeof(t))
#define _IOW(g, n, t)	_IOC(IOC_IN, (g), (n), sizeof(t))
#define _IOWR(g, n, t)	_IOC(IOC_INOUT, (g), (n), sizeof(t))

#endif
