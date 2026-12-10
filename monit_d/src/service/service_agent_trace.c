// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_agent_trace.c
 * @brief Monitor service Agent 执行追踪域：trace 启停/状态推进/循环检测/
 *        导出/汇总/活跃 Agent 列表。
 *
 * 2026-08-27 域拆分（原 service.c 900 行 → 3 文件）：生命周期与配置域见
 * service.c，指标/日志/告警/健康/报告域见 service_subsystems.c。
 */

#include "airy_memory.h"
#include "daemon_errors.h"
#include "daemon_platform_ext.h"
#include "monitor_service_internal.h"
#include "svc_logger.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* 单条轨迹的采样点容量：循环检测需要至少 3 个点（check_loop），
 * 256 点足以覆盖一个任务窗口内的状态迁移而不至于长期占内存。 */
#define MONITOR_TRACE_POINT_CAPACITY 256

int monitor_service_start_agent_trace(monitor_service_t *service,
                                      const char *agent_id,
                                      const char *task_id,
                                      const loop_detection_config_t *loop_config
                                     ,
                                      agent_execution_trace_t **trace)
{
    if (!service || !trace) {
        return AIRY_ERR_INVALID_PARAM;
    }

    if (!service->config.enable_tracing) {
        AIRY_ERROR(AIRY_ERR_STATE_ERROR, "tracing is disabled");
    }

    airy_mtx_lock(&service->trace_lock);

    if (service->trace_count >= MAX_TRACES) {
        AIRY_FREE(service->traces[0].trace_id);
        AIRY_FREE(service->traces[0].operation_name);
        AIRY_FREE(service->traces[0].service_name);
        AIRY_MEMMOVE(&service->traces[0], &service->traces[1],
                     (service->trace_count - 1) * sizeof(trace_entry_t));
        service->trace_count--;
    }

    trace_entry_t *entry = &service->traces[service->trace_count];
    char tid[64];
    snprintf(tid, sizeof(tid), "trace-%zu-%lu", service->trace_count,
             (unsigned long)airy_time_wall_ms());
    entry->trace_id = AIRY_STRDUP(tid);
    if (!entry->trace_id) {
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_ENOMEM;
    }
    entry->operation_name = task_id ? AIRY_STRDUP(task_id) : AIRY_STRDUP("unknown");
    if (!entry->operation_name) {
        AIRY_FREE(entry->trace_id);
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_ENOMEM;
    }
    entry->service_name = agent_id ? AIRY_STRDUP(agent_id) : NULL;
    if (agent_id && !entry->service_name) {
        AIRY_FREE(entry->operation_name);
        AIRY_FREE(entry->trace_id);
        airy_mtx_unlock(&service->trace_lock);
        return AIRY_ENOMEM;
    }
    entry->start_time = airy_time_wall_ms();
    entry->end_time = 0;
    entry->status = 0;
    entry->span_count = 0;
    service->trace_count++;

    agent_execution_trace_t *t =
        (agent_execution_trace_t *)AIRY_CALLOC(1, sizeof(agent_execution_trace_t));
    if (t) {
        t->agent_id = agent_id ? AIRY_STRDUP(agent_id) : NULL;
        if (agent_id && !t->agent_id) {
            AIRY_FREE(t);
            t = NULL;
        } else {
            t->task_id = task_id ? AIRY_STRDUP(task_id) : NULL;
            if (task_id && !t->task_id) {
                AIRY_FREE(t->agent_id);
                AIRY_FREE(t);
                t = NULL;
            }
        }
    }
    if (t) {
        /* Backfill trace_id: the external trace handle must carry the
         * internally generated tid; otherwise end_agent_trace's trace_id
         * matching never hits, end_time stays 0, and get_active_agents always
         * reports ended traces as active (original defect). */
        t->trace_id = AIRY_STRDUP(tid);
        if (!t->trace_id) {
            AIRY_FREE(t->agent_id);
            AIRY_FREE(t->task_id);
            AIRY_FREE(t);
            t = NULL;
        } else {
            t->current_state = AGENT_STATE_INITIALIZING;
            /* 容量原先恒为 0（calloc 后从未赋值），update_agent_state 的
             * trace_point 写入分支永远不成立，循环检测因此永不触发。
             * 这里显式分配采样点数组并写入容量。 */
            t->trace_points = (agent_trace_point_t *)AIRY_CALLOC(
                MONITOR_TRACE_POINT_CAPACITY, sizeof(agent_trace_point_t));
            if (!t->trace_points) {
                AIRY_FREE(t->trace_id);
                AIRY_FREE(t->agent_id);
                AIRY_FREE(t->task_id);
                AIRY_FREE(t);
                t = NULL;
            } else {
                t->trace_point_capacity = MONITOR_TRACE_POINT_CAPACITY;
                t->start_time = airy_time_wall_ms();
                /* loop_config 为 NULL 时填默认；时间判据默认关闭，避免把
                 * 正常长任务误判成循环（见 monitor_service.h 宏注释）。 */
                if (loop_config) {
                    t->loop_config = *loop_config;
                } else {
                    loop_detection_config_t def = LOOP_DETECTION_CONFIG_DEFAULT;
                    t->loop_config = def;
                }
                /* 0/越界窗口无法构成判定窗口，回落默认 10。 */
                if (t->loop_config.pattern_window_size < 3) {
                    t->loop_config.pattern_window_size = 10;
                }
                if (t->loop_config.mode > LOOP_DETECTION_HYBRID) {
                    t->loop_config.mode = LOOP_DETECTION_HYBRID;
                }
                /* 采样点不采集资源用量：RESOURCE_BASED 显式声明不生效。 */
                if (t->loop_config.mode == LOOP_DETECTION_RESOURCE_BASED) {
                    SVC_LOG_WARN("trace[%s]: resource-based loop detection is inactive "
                                 "(no resource samples collected)",
                                 tid);
                }
            }
        }
    }

    *trace = t;
    airy_mtx_unlock(&service->trace_lock);
    if (!t) {
        return AIRY_ENOMEM;
    }
    return AIRY_SUCCESS;
}

int monitor_service_update_agent_state(monitor_service_t *service, agent_execution_trace_t *trace,
                                       agent_execution_state_t new_state, const char *location)
{
    if (!service || !trace) {
        return AIRY_ERR_INVALID_PARAM;
    }

    if (!service->config.enable_tracing) {
        AIRY_ERROR(AIRY_ERR_STATE_ERROR, "tracing is disabled");
    }

    trace->current_state = new_state;

    uint64_t now = airy_time_wall_ms();
    switch (new_state) {
    case AGENT_STATE_CREATED:
        trace->start_time = now;
        break;
    case AGENT_STATE_RUNNING:
        if (!trace->last_update_time || trace->last_update_time < now - 1000)
            trace->last_update_time = now;
        break;
    case AGENT_STATE_WAITING:
    case AGENT_STATE_THINKING:
    case AGENT_STATE_EXECUTING:
    case AGENT_STATE_EXECUTING_TOOL:
        if (location && trace->trace_point_count < trace->trace_point_capacity) {
            size_t idx = trace->trace_point_count++;
            agent_trace_point_t *tp = &trace->trace_points[idx];
            tp->timestamp = now;
            tp->state = new_state;
            AIRY_FREE(tp->location);
            tp->location = AIRY_STRDUP(location);
            tp->loop_count = 0;
            tp->memory_usage = 0;
            tp->cpu_usage = 0.0;
        }

        /* 迭代计数与采样点容量无关：点位缓冲满后仍累计。 */
        trace->iteration_count++;

        /* 生产路径：每次状态推进都做一次循环检测，而不是只在单测里
         * 显式调用 check_loop。此前嵌在「有 location 且点位未满」分支
         * 内：location 为 NULL 或点位缓冲满后检测即停摆。检测失败不
         * 影响状态推进。 */
        {
            bool is_loop = false;
            double confidence = 0.0;
            (void)monitor_service_check_loop(service, trace, &is_loop, &confidence);
        }
        break;
    case AGENT_STATE_COMPLETED:
    case AGENT_STATE_FAILED:
    case AGENT_STATE_CANCELLED:
    case AGENT_STATE_STUCK:
        trace->last_update_time = now;
        break;
    default:
        break;
    }

    return AIRY_SUCCESS;
}

int monitor_service_check_loop(monitor_service_t *service, agent_execution_trace_t *trace,
                               bool *is_loop, double *confidence)
{
    if (!service || !trace || !is_loop || !confidence) {
        return AIRY_ERR_INVALID_PARAM;
    }

    *is_loop = false;
    *confidence = 0.0;

    const loop_detection_config_t *cfg = &trace->loop_config;
    bool pattern_hit = false;
    bool time_hit = false;
    bool iteration_hit = false;
    double ratio = 0.0;

    /* 时间判据：elapsed 超过阈值即视为卡死不前进；start_time 缺失时退回
     * 最后更新时间，避免 0 起点把 elapsed 算成 epoch 至今。 */
    uint64_t start = trace->start_time ? trace->start_time : trace->last_update_time;
    uint64_t now = airy_time_wall_ms();
    uint64_t elapsed = (start && now > start) ? now - start : 0;
    if ((cfg->mode == LOOP_DETECTION_TIME_BASED || cfg->mode == LOOP_DETECTION_HYBRID) &&
        cfg->max_execution_time_ms > 0 && elapsed > cfg->max_execution_time_ms) {
        time_hit = true;
    }

    /* 迭代上限：与模式无关的硬保护，超过即判循环。用 iteration_count
     * 而非 trace_point_count——后者在容量处封顶，默认 1000 次上限永远
     * 触发不了。 */
    if (cfg->max_loop_iterations > 0 && trace->iteration_count >= cfg->max_loop_iterations) {
        iteration_hit = true;
    }

    /* 模式重复判据：窗口内相同 location 的点对占比。窗口大小取配置，
     * 原实现硬编码 i+5 且从 i+2 起跳，窗口/阈值都不生效。 */
    if ((cfg->mode == LOOP_DETECTION_PATTERN_BASED || cfg->mode == LOOP_DETECTION_HYBRID) &&
        trace->trace_points && trace->trace_point_count >= 3) {
        size_t window = cfg->pattern_window_size >= 3 ? cfg->pattern_window_size : 10;
        size_t loop_count = 0;
        size_t total_pairs = 0;
        for (size_t i = 0; i < trace->trace_point_count; i++) {
            for (size_t j = i + 1;
                 j < trace->trace_point_count && j <= i + window; j++) {
                const agent_trace_point_t *pi = &trace->trace_points[i];
                const agent_trace_point_t *pj = &trace->trace_points[j];
                if (!pi->location || !pj->location) {
                    continue;
                }
                total_pairs++;
                if (strcmp(pi->location, pj->location) == 0) {
                    loop_count++;
                }
            }
        }
        if (total_pairs > 0) {
            ratio = (double)loop_count / (double)total_pairs;
            if (ratio > (double)service->config.loop_threshold) {
                pattern_hit = true;
            }
        }
    }

    if (!pattern_hit && !time_hit && !iteration_hit) {
        return AIRY_SUCCESS;
    }

    double conf = 0.0;
    if (pattern_hit) {
        conf = ratio > 0.9 ? 0.95 : ratio;
    }
    if (time_hit && conf < 0.9) {
        conf = 0.9;
    }
    if (iteration_hit && conf < 0.85) {
        conf = 0.85;
    }

    *is_loop = true;
    *confidence = conf;
    trace->loop_detected = true;
    trace->loop_confidence = conf;

    /* 只在首次判定时计数并告警，避免每个采样点刷同一条日志。 */
    if (!trace->is_suspected_loop) {
        trace->is_suspected_loop = true;
        trace->loop_detection_count++;
        if (cfg->enable_alerting) {
            SVC_LOG_WARN("loop detected: agent=%s task=%s points=%zu elapsed=%llums "
                         "ratio=%.3f confidence=%.2f",
                         trace->agent_id ? trace->agent_id : "unknown",
                         trace->task_id ? trace->task_id : "unknown",
                         trace->trace_point_count, (unsigned long long)elapsed, ratio,
                         conf);
        }
    }

    return AIRY_SUCCESS;
}

int monitor_service_end_agent_trace(monitor_service_t *service, agent_execution_trace_t *trace,
                                    agent_execution_state_t final_state)
{
    if (!service || !trace) {
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&service->trace_lock);
    for (size_t i = 0; i < service->trace_count; i++) {
        if (service->traces[i].trace_id && trace->trace_id &&
            strcmp(service->traces[i].trace_id, trace->trace_id) == 0) {
            service->traces[i].end_time = airy_time_wall_ms();
            /* 终态必须落真实值：原先恒写 0，导致“已失败/已取消”的轨迹在
             * 汇总里被当作成功或未知。 */
            service->traces[i].status = (int)final_state;
            break;
        }
    }
    airy_mtx_unlock(&service->trace_lock);

    trace->end_time = airy_time_wall_ms();
    trace->current_state = final_state;

    AIRY_FREE(trace->agent_id);
    AIRY_FREE(trace->task_id);
    AIRY_FREE(trace->trace_id);
    AIRY_FREE(trace->service_name);

    if (trace->trace_points) {
        for (size_t i = 0; i < trace->trace_point_count; i++) {
            AIRY_FREE(trace->trace_points[i].location);
        }
        AIRY_FREE(trace->trace_points);
    }

    if (trace->locations) {
        for (size_t i = 0; i < trace->location_count; i++) {
            AIRY_FREE(trace->locations[i]);
        }
        AIRY_FREE(trace->locations);
    }
    AIRY_FREE(trace->location_times);

    AIRY_FREE(trace);
    return AIRY_SUCCESS;
}

/* O-55 残留收口：导出件必须携带轨迹点明细（时间/状态/位置/循环数/
 * 内存/CPU），而非只出计数。位置串为任意输入，JSON 分支按 JSON 规则
 * 转义；缓冲按点位数与各字符串长度动态 sizing。 */
static size_t trace_appendf(char *buf, size_t cap, size_t off, const char *fmt, ...)
{
    if (off + 1 >= cap) {
        return off;
    }
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + off, cap - off, fmt, ap);
    va_end(ap);
    if (m < 0) {
        return off;
    }
    if ((size_t)m >= cap - off) {
        return cap - 1; /* 已截断：调用方靠 sizing 保证不会走到 */
    }
    return off + (size_t)m;
}

/* 写入带引号的 JSON 字符串（含引号），转义引号/反斜杠/控制符。 */
static size_t trace_json_put_string(char *buf, size_t cap, size_t off, const char *s)
{
    static const char HEX[] = "0123456789abcdef";
    if (!s) {
        s = "";
    }
    if (off + 2 >= cap) {
        return off;
    }
    buf[off++] = '"';
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        const char *esc = NULL;
        switch (c) {
        case '"': esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\b': esc = "\\b"; break;
        case '\f': esc = "\\f"; break;
        case '\n': esc = "\\n"; break;
        case '\r': esc = "\\r"; break;
        case '\t': esc = "\\t"; break;
        default: break;
        }
        if (esc) {
            if (off + 2 >= cap) {
                return off;
            }
            buf[off++] = esc[0];
            buf[off++] = esc[1];
        } else if (c < 0x20) {
            if (off + 6 >= cap) {
                return off;
            }
            buf[off++] = '\\';
            buf[off++] = 'u';
            buf[off++] = '0';
            buf[off++] = '0';
            buf[off++] = HEX[c >> 4];
            buf[off++] = HEX[c & 0xF];
        } else {
            if (off + 1 >= cap) {
                return off;
            }
            buf[off++] = (char)c;
        }
    }
    if (off + 1 >= cap) {
        return off;
    }
    buf[off++] = '"';
    return off;
}

int monitor_service_export_agent_trace(monitor_service_t *service, agent_execution_trace_t *trace,
                                       const char *format, char **data, size_t *size)
{
    if (!service || !data || !size) {
        return AIRY_ERR_INVALID_PARAM;
    }

    const char *fmt = format ? format : "json";
    /* trace_id 必须取轨迹自身的 trace_id；原先误用 agent_id 冒充，
     * 导出件无法与 start/end 的 trace_id 对齐。 */
    const char *trace_id = trace && trace->trace_id ? trace->trace_id : "unknown";
    const char *agent_id = trace && trace->agent_id ? trace->agent_id : "unknown";
    const char *task_id = trace && trace->task_id ? trace->task_id : "";
    int state = trace ? (int)trace->current_state : -1;
    size_t point_count = trace ? trace->trace_point_count : 0;

    size_t loc_bytes = 0;
    for (size_t i = 0; trace && i < point_count && i < trace->trace_point_capacity; i++) {
        loc_bytes += trace->trace_points[i].location ? strlen(trace->trace_points[i].location) : 0;
    }
    /* 头部 512 + 每点固定 96 + location 转义两倍余量 + id 三倍余量。 */
    size_t cap = 512 + point_count * 96 + 2 * loc_bytes +
                 3 * (strlen(trace_id) + strlen(agent_id) + strlen(task_id)) + 16;
    char *buf = (char *)AIRY_MALLOC(cap);
    if (!buf) {
        return AIRY_ENOMEM;
    }

    size_t off = 0;
    if (strcmp(fmt, "json") == 0) {
        off = trace_appendf(buf, cap, 0, "{\"trace_id\":");
        off = trace_json_put_string(buf, cap, off, trace_id);
        off = trace_appendf(buf, cap, off, ",\"agent_id\":");
        off = trace_json_put_string(buf, cap, off, agent_id);
        off = trace_appendf(buf, cap, off, ",\"task_id\":");
        off = trace_json_put_string(buf, cap, off, task_id);
        off = trace_appendf(buf, cap, off, ",\"state\":%d,\"trace_points\":%zu,\"points\":[",
                            state, point_count);
        for (size_t i = 0; trace && i < point_count && i < trace->trace_point_capacity; i++) {
            const agent_trace_point_t *tp = &trace->trace_points[i];
            off = trace_appendf(buf, cap, off,
                                "%s{\"t\":%llu,\"state\":%d,\"loop_count\":%zu,"
                                "\"mem\":%zu,\"cpu\":%.3f,\"loc\":",
                                i ? "," : "", (unsigned long long)tp->timestamp, (int)tp->state,
                                tp->loop_count, tp->memory_usage, tp->cpu_usage);
            off = trace_json_put_string(buf, cap, off, tp->location);
            off = trace_appendf(buf, cap, off, "}");
        }
        off = trace_appendf(buf, cap, off, "],\"format\":\"json\"}");
    } else {
        off = trace_appendf(buf, cap, 0,
                            "trace_id=%s\nagent_id=%s\ntask_id=%s\nstate=%d\ntrace_points=%zu\n"
                            "format=%s\n",
                            trace_id, agent_id, task_id, state, point_count, fmt);
        for (size_t i = 0; trace && i < point_count && i < trace->trace_point_capacity; i++) {
            const agent_trace_point_t *tp = &trace->trace_points[i];
            off = trace_appendf(buf, cap, off,
                                "point[%zu]: t=%llu state=%d loc=%s loop_count=%zu mem=%zu "
                                "cpu=%.3f\n",
                                i, (unsigned long long)tp->timestamp, (int)tp->state,
                                tp->location ? tp->location : "", tp->loop_count, tp->memory_usage,
                                tp->cpu_usage);
        }
    }
    buf[cap - 1] = '\0';

    *data = buf;
    *size = strlen(buf);
    return AIRY_SUCCESS;
}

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

int monitor_service_list_traces(monitor_service_t *service, monitor_trace_info_t **out,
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

