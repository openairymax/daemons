// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_trace_query.c
 * @brief Monitor 服务 Agent 执行追踪查询域：活跃列表、轨迹快照与句柄操作。
 */

#include "airy_memory.h"
#include "daemon_errors.h"
#include "daemon_platform_ext.h"
#include "monitor_service_internal.h"

#include <stdio.h>
#include <string.h>

int monitor_service_get_active_agents(monitor_service_t *service, char ***agent_ids, size_t *count)
{
    if (!service || !agent_ids || !count) {
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&service->trace_lock);

    size_t active = 0;
    for (size_t i = 0; i < service->trace_count; i++) {
        if (service->traces[i].end_time == 0) {
            active++;
        }
    }

    if (active == 0) {
        *agent_ids = NULL;
        *count = 0;
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_SUCCESS;
    }

    char **ids = (char **)AIRY_CALLOC(active, sizeof(char *));
    if (!ids) {
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_ENOMEM;
    }
    size_t idx = 0;
    for (size_t i = 0; i < service->trace_count && idx < active; i++) {
        if (service->traces[i].end_time == 0 && service->traces[i].service_name) {
            ids[idx++] = AIRY_STRDUP(service->traces[i].service_name);
        }
    }

    *agent_ids = ids;
    *count = active;

    airy_mtx_unlock(&service->trace_lock);
    return AIRY_SUCCESS;
}

int monitor_traces(monitor_service_t *service, monitor_trace_info_t **out,
                                size_t *count)
{
    if (!service || !out || !count) {
        return AIRY_ERR_INVALID_PARAM;
    }
    *out = NULL;
    *count = 0;

    airy_mtx_lock(&service->trace_lock);
    size_t total = service->trace_count;
    if (total == 0) {
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_SUCCESS;
    }

    monitor_trace_info_t *snap =
        (monitor_trace_info_t *)AIRY_CALLOC(total, sizeof(monitor_trace_info_t));
    if (!snap) {
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_ENOMEM;
    }

    for (size_t i = 0; i < total; i++) {
        const trace_entry_t *e = &service->traces[i];
        if (e->trace_id)
            snprintf(snap[i].trace_id, sizeof(snap[i].trace_id), "%s", e->trace_id);
        if (e->operation_name)
            snprintf(snap[i].operation_name, sizeof(snap[i].operation_name), "%s",
                     e->operation_name);
        if (e->service_name)
            snprintf(snap[i].service_name, sizeof(snap[i].service_name), "%s", e->service_name);
        snap[i].start_time = e->start_time;
        snap[i].end_time = e->end_time;
        snap[i].status = e->status;
        snap[i].state = e->state;
        snap[i].span_count = e->span_count;
    }

    *out = snap;
    *count = total;

    airy_mtx_unlock(&service->trace_lock);
    return AIRY_SUCCESS;
}

/* 在持 trace_lock 前提下按 trace_id 找活跃槽位；-1 表示未命中。 */
static int trace_slot_locked(monitor_service_t *service, const char *trace_id)
{
    for (size_t i = 0; i < MAX_ACTIVE_AGENT_TRACES; i++) {
        agent_execution_trace_t *t = service->active_agent_traces[i];
        if (t && t->trace_id && strcmp(t->trace_id, trace_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int monit_trace_add(monitor_service_t *service, agent_execution_trace_t *trace)
{
    if (!service || !trace || !trace->trace_id) {
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&service->trace_lock);
    int slot = -1;
    for (size_t i = 0; i < MAX_ACTIVE_AGENT_TRACES; i++) {
        if (!service->active_agent_traces[i]) {
            slot = (int)i;
            break;
        }
    }
    if (slot >= 0) {
        service->active_agent_traces[slot] = trace;
    }
    airy_mtx_unlock(&service->trace_lock);

    return slot >= 0 ? AIRY_SUCCESS : AIRY_ENOMEM;
}

int monit_trace_apply(monitor_service_t *service, const char *trace_id, monit_trace_op_t op,
                      int state, const char *arg, char **data, size_t *size)
{
    if (!service || !trace_id) {
        return AIRY_ERR_INVALID_PARAM;
    }

    int ret = AIRY_SUCCESS;

    /* 查表与调用收敛在同一临界区：update/export 不取 trace_lock，可在锁内
     * 直接执行；end 自身取 trace_lock，故先在锁内摘除槽位（摘除后其他线程
     * 再也查不到该句柄，不会与随后的释放竞争），解锁后再调用。 */
    airy_mtx_lock(&service->trace_lock);
    int slot = trace_slot_locked(service, trace_id);
    if (slot < 0) {
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_ERR_NOT_FOUND;
    }
    agent_execution_trace_t *trace = service->active_agent_traces[slot];

    switch (op) {
    case MONIT_TRACE_OP_UPDATE:
        ret = monitor_service_update_agent_state(service, trace, (agent_execution_state_t)state,
                                                 arg);
        if (ret == AIRY_SUCCESS) {
            /* 汇总环同步：span_count 取真实采样点数，state 取当前状态，
             * 使 /traces 与 list 反映实时推进而非启动时的初值。 */
            for (size_t i = 0; i < service->trace_count; i++) {
                if (service->traces[i].trace_id && trace->trace_id &&
                    strcmp(service->traces[i].trace_id, trace->trace_id) == 0) {
                    service->traces[i].state = state;
                    service->traces[i].span_count = trace->trace_point_count;
                    break;
                }
            }
        }
        break;
    case MONIT_TRACE_OP_EXPORT:
        ret = monitor_service_export_agent_trace(service, trace, arg, data, size);
        break;
    case MONIT_TRACE_OP_END:
        service->active_agent_traces[slot] = NULL;
        break;
    default:
        ret = AIRY_ERR_INVALID_PARAM;
        break;
    }
    airy_mtx_unlock(&service->trace_lock);

    if (op == MONIT_TRACE_OP_END) {
        ret = monitor_service_end_agent_trace(service, trace, (agent_execution_state_t)state);
    }

    return ret;
}
