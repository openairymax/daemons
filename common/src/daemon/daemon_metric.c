// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file daemon_metric.c
 * @brief Daemon 域指标上报实现：monit_d observe_record_metric 的 best-effort 客户端。
 */

#include "daemon_metric.h"

#include "airy_memory.h"
#include "daemon_rpc_client.h"
#include "platform.h"

#include <cjson/cJSON.h>
#include <stdio.h>
#include <string.h>

#define DM_RPC_TIMEOUT_MS 300u
#define DM_SOCK_MAX 512

static int dm_metric_call(const char *params)
{
    char sock[DM_SOCK_MAX];
    char *result = NULL;
    const char *path = airy_runtime_dir_socket("monit.sock");
    int rc;

    if (!path || !path[0])
        return -1;
    snprintf(sock, sizeof(sock), "%s", path);
    rc = daemon_rpc_call(sock, "observe_record_metric", params, &result, DM_RPC_TIMEOUT_MS);
    AIRY_FREE(result);
    return rc == 0 ? 0 : -1;
}

int dm_metric_up(const char *name, double value, const char *type, const char *unit)
{
    cJSON *obj;
    char *params;
    int rc;

    if (!name || !name[0])
        return -1;
    obj = cJSON_CreateObject();
    if (!obj)
        return -1;
    cJSON_AddStringToObject(obj, "name", name);
    cJSON_AddNumberToObject(obj, "value", value);
    cJSON_AddStringToObject(obj, "type", type ? type : "gauge");
    if (unit)
        cJSON_AddStringToObject(obj, "unit", unit);
    params = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!params)
        return -1;
    rc = dm_metric_call(params);
    AIRY_FREE(params);
    return rc;
}

void dm_metric_add(const char *name, double delta, const char *unit)
{
    (void) dm_metric_up(name, delta, "counter", unit);
}

void dm_metric_set(const char *name, double value, const char *unit)
{
    (void) dm_metric_up(name, value, "gauge", unit);
}
