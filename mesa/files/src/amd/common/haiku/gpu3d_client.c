/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * The gpu3d client helpers of the Haiku ac_drm_* backend: the ioctl wrapper, the status_t -> errno
 * map Mesa's Linux code expects (docs/3D-KERNEL-INTERFACE.md 3.3), and finding the /dev/gpu node of
 * a caller's fd so the backend can open its own client on it.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gpu3d_client.h"

/* The kernel's status codes as the negative errno Linux amdgpu returns for the same condition. */
int
gpu3d_errno(status_t st)
{
   switch (st) {
   case B_OK:
      return 0;
   case B_TIMED_OUT:
      return -ETIME;
   case B_NO_MEMORY:
      return -ENOMEM;
   case B_CANCELED:
      return -ECANCELED;
   case B_NOT_ALLOWED:
      return -EACCES;
   case B_BAD_VALUE:
      return -EINVAL;
   case B_BAD_ADDRESS:
      return -EFAULT;
   case B_BUSY:
      return -EBUSY;
   case B_WOULD_BLOCK:
      return -EAGAIN;
   case B_INTERRUPTED:
      return -EINTR;
   case B_NAME_NOT_FOUND:
      return -ENOENT;
   case B_NO_INIT:
      return -ENODEV;
   case B_UNSUPPORTED:
      return -EOPNOTSUPP;
   case B_DEV_INVALID_IOCTL:
   case B_FROM_POSIX_ERROR(ENOTTY):	/* fd.cpp turns B_DEV_INVALID_IOCTL into ENOTTY: "not supported" */
      return -ENOSYS;
   default:
      return -EIO;
   }
}

/* The failed call's errno as above. Mesa is built with B_USE_POSITIVE_POSIX_ERRORS, so errno is
 * libroot's negative value negated by libposix_error_mapper; B_NO_MEMORY, which cannot be negated,
 * comes back as ENOMEM. */
int
gpu3d_errno_last(void)
{
   return gpu3d_errno(errno == ENOMEM ? B_NO_MEMORY : B_FROM_POSIX_ERROR(errno));
}

/* libdrm's calls return -errno and leave errno set; vk_drm_syncobj reads errno (ETIME). */
int
gpu3d_set_errno(int r)
{
   if (r)
      errno = -r;
   return r;
}

int
gpu3d_ioctl(int fd, uint32_t op, void *arg, size_t len)
{
   int r;
   do {
      r = ioctl(fd, op, arg, len) < 0 ? gpu3d_errno_last() : 0;
   } while (r == -EINTR);	/* as drmIoctl */
   return gpu3d_set_errno(r);
}

/* Opens a new file (a new gpu3d client) on the /dev/gpu node the caller's fd refers to. */
int
gpu3d_open_node(int user_fd, int *fd, dev_t *dev, ino_t *ino)
{
   struct stat want, st;
   if (fstat(user_fd, &want) != 0)
      return gpu3d_set_errno(gpu3d_errno_last());
   *dev = want.st_dev;
   *ino = want.st_ino;

   DIR *d = opendir("/dev/gpu");
   if (d == NULL)
      return gpu3d_set_errno(-ENODEV);
   int r = -ENODEV;
   struct dirent *e;
   while ((e = readdir(d)) != NULL) {
      char path[PATH_MAX];
      snprintf(path, sizeof(path), "/dev/gpu/%s", e->d_name);
      if (stat(path, &st) == 0 && st.st_dev == want.st_dev && st.st_ino == want.st_ino) {
         *fd = open(path, O_RDWR | O_CLOEXEC);
         /* the driver's 65th open file is B_NO_MEMORY: -ENOMEM */
         r = *fd >= 0 ? 0 : gpu3d_errno_last();
         break;
      }
   }
   closedir(d);
   return gpu3d_set_errno(r);
}

/* A relative ns timeout as gpu3d's absolute one (system_time() based, the CLOCK_MONOTONIC base). */
int64_t
gpu3d_abs_timeout(uint64_t rel_ns)
{
   if (rel_ns == AMDGPU_TIMEOUT_INFINITE || rel_ns >= (uint64_t)INT64_MAX)
      return INT64_MAX;
   int64_t now = system_time() * 1000;
   return rel_ns > (uint64_t)(INT64_MAX - now) ? INT64_MAX : now + (int64_t)rel_ns;
}
