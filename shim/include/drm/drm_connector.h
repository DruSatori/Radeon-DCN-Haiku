/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Only what vendored drm_dp_helper.h names in prototypes (never called by DC).
 */
#ifndef HDCN_DRM_CONNECTOR_H
#define HDCN_DRM_CONNECTOR_H
#include <hdcn_linux.h>
enum drm_connector_status {
	connector_status_connected = 1,
	connector_status_disconnected = 2,
	connector_status_unknown = 3,
};
#endif
