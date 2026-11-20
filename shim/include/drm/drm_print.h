/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * DRM logging names used by DC, routed to hdcn_log. The device argument of
 * drm_*() is never evaluated (DC passes adev_to_drm() or NULL).
 */
#ifndef HDCN_DRM_PRINT_H
#define HDCN_DRM_PRINT_H
#include <hdcn_linux.h>
#define DRM_ERROR(fmt, ...)		hdcn_log(HDCN_ERR, fmt, ##__VA_ARGS__)
#define DRM_WARN(fmt, ...)		hdcn_log(HDCN_WARN, fmt, ##__VA_ARGS__)
#define DRM_INFO(fmt, ...)		hdcn_log(HDCN_INFO, fmt, ##__VA_ARGS__)
#define DRM_DEBUG(fmt, ...)		hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define DRM_DEBUG_KMS(fmt, ...)		hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define DRM_DEBUG_DRIVER(fmt, ...)	hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define DRM_DEBUG_ATOMIC(fmt, ...)	hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define DRM_DEBUG_DP(fmt, ...)		hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define drm_err(d, fmt, ...)		hdcn_log(HDCN_ERR, fmt, ##__VA_ARGS__)
#define drm_warn(d, fmt, ...)		hdcn_log(HDCN_WARN, fmt, ##__VA_ARGS__)
#define drm_info(d, fmt, ...)		hdcn_log(HDCN_INFO, fmt, ##__VA_ARGS__)
#define drm_dbg(d, fmt, ...)		hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define drm_dbg_kms(d, fmt, ...)	hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define drm_dbg_dp(d, fmt, ...)		hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define drm_dbg_driver(d, fmt, ...)	hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define drm_dbg_atomic(d, fmt, ...)	hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define drm_printf(p, fmt, ...)		hdcn_log(HDCN_INFO, fmt, ##__VA_ARGS__)
#define drm_printf_indent(p, i, fmt, ...) hdcn_log(HDCN_INFO, fmt, ##__VA_ARGS__)
#define adev_to_drm(adev)		((struct drm_device *)0)
#endif
