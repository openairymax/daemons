// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file svc_probe.h
 * @brief HTTP 传输层健康与统计探针入口（与 svc.c 解耦以控制单文件体量）。
 */

#ifndef GATEWAY_D_SVC_PROBE_H
#define GATEWAY_D_SVC_PROBE_H

#include <stddef.h>

#include "gateway_service.h"
#ifdef GATEWAY_HAS_HTTP
#include "http_gateway.h"
#endif

int gw_health_probe(void *data, char *detail, size_t cap);
int gw_stats_probe(void *data, gateway_stats_snapshot_t *out);

#endif
