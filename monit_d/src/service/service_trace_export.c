// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_trace_export.c
 * @brief Monitor 服务 Agent 执行追踪导出域：JSON/文本轨迹投影与转义辅助。
 */

#include "airy_memory.h"
#include "daemon_errors.h"
#include "daemon_platform_ext.h"
#include "monitor_service_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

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
