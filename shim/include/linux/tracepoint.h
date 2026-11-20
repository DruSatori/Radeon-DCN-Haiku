/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Tracepoints compile to typed no-op inline functions: TRACE_EVENT(name,
 * TP_PROTO(...), ...) defines static inline void trace_name(...) {}, so the
 * call sites in DC keep their argument type checks and cost nothing.
 */
#ifndef HDCN_LINUX_TRACEPOINT_H
#define HDCN_LINUX_TRACEPOINT_H
#include <hdcn_linux.h>
/* DRM objects named in amdgpu_dm_trace.h prototypes (never defined here) */
struct drm_atomic_commit;
struct drm_connector_state;
struct drm_crtc_state;
struct drm_plane_state;
#define TP_PROTO(...)		__VA_ARGS__
#define TP_ARGS(...)		__VA_ARGS__
#define TRACE_EVENT(name, proto, args, tstruct, assign, print) \
	static inline void trace_##name(proto) { }
#define DECLARE_EVENT_CLASS(name, proto, args, tstruct, assign, print)
#define DEFINE_EVENT(tmpl, name, proto, args) \
	static inline void trace_##name(proto) { }
#endif
