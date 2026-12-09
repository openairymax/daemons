// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_trace.c
 * @brief Agent 执行轨迹上报（monit_d trace_* RPC，best-effort）。
 *
 * 与 agent_d_monitor.c 分离的原因：run 引擎（agent_run_exec.c）在
 * agent.run 生命周期上报轨迹，而引擎被单元测试以白盒方式直接编译，
 * 测试目标不链接监控线程域（空闲回收/性能采样）的依赖。轨迹面只依赖
 * cJSON + 平台 socket 路径 + daemon RPC 客户端，独立成编译单元后
 * 测试与生产可共用同一份实现，避免在测试里放桩掩盖真实行为。
 *
 * monit_d 的轨迹 API 此前只有定义、没有生产调用方，监控面板永远看不到
 * 运行中的 Agent。这里在生命周期上报开始/状态/结束三帧：best-effort
 * （1s 短超时 + 客户端负缓存），监控不可用不得改变 run 结果。
 * AIRY_AGENT_TRACE=0 可显式关闭。
 */

#include "monitor/agent_trace.h"

#include "airy_memory.h"
#include "daemon_rpc_client.h"
#include "platform.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int trace_enabled(void)
{
    const char *v = getenv("AIRY_AGENT_TRACE");
    return !(v && v[0] && strcmp(v, "0") == 0);
}

static int trace_call(const char *method, const char *params, char **out)
{
    char sock[AIRY_PATH_MAX];
    const char *path = airy_runtime_dir_socket("monit.sock");
    if (!path || !path[0])
        return -1;
    /* 路径缓冲是线程局部静态区，先复制再发起调用。 */
    snprintf(sock, sizeof(sock), "%s", path);
    return daemon_rpc_call(sock, method, params, out, 1000);
}

/* 开始一帧轨迹：成功时把 monit 生成的 trace_id 写入调用方缓冲，后续
 * 更新与结束帧用它定位；失败（监控未启动等）返回非 0，调用方忽略。 */
int agent_trace_start(const char *agent_id, const char *task_id, char *trace_id,
                      size_t trace_id_cap)
{
    if (trace_id && trace_id_cap)
        trace_id[0] = '\0';
    if (!trace_enabled() || !agent_id || !agent_id[0])
        return 0;

    cJSON *p = cJSON_CreateObject();
    if (!p)
        return -1;
    cJSON_AddStringToObject(p, "agent_id", agent_id);
    if (task_id && task_id[0])
        cJSON_AddStringToObject(p, "task_id", task_id);
    char *params = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);
    if (!params)
        return -1;

    char *res = NULL;
    int rc = trace_call("trace_start", params, &res);
    AIRY_FREE(params);
    if (rc != 0 || !res) {
        SVC_LOG_DEBUG("agent trace start skipped (agent=%s rc=%d)", agent_id, rc);
        AIRY_FREE(res);
        return rc;
    }
    cJSON *r = cJSON_Parse(res);
    AIRY_FREE(res);
    cJSON *tid = r ? cJSON_GetObjectItem(r, "trace_id") : NULL;
    if (cJSON_IsString(tid) && tid->valuestring && tid->valuestring[0] && trace_id &&
        trace_id_cap)
        snprintf(trace_id, trace_id_cap, "%s", tid->valuestring);
    cJSON_Delete(r);
    return 0;
}

/* 状态推进帧：location 是可选的执行位置（工具名/阶段名）。 */
void agent_trace_update(const char *trace_id, int state, const char *location)
{
    if (!trace_enabled() || !trace_id || !trace_id[0])
        return;
    cJSON *p = cJSON_CreateObject();
    if (!p)
        return;
    cJSON_AddStringToObject(p, "trace_id", trace_id);
    cJSON_AddNumberToObject(p, "state", state);
    if (location && location[0])
        cJSON_AddStringToObject(p, "location", location);
    char *params = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);
    if (!params)
        return;
    char *res = NULL;
    (void)trace_call("trace_update", params, &res);
    AIRY_FREE(params);
    AIRY_FREE(res);
}

/* 终态帧：COMPLETED / FAILED / CANCELLED，由调用方按真实终态裁决。 */
void agent_trace_end(const char *trace_id, int state)
{
    if (!trace_enabled() || !trace_id || !trace_id[0])
        return;
    cJSON *p = cJSON_CreateObject();
    if (!p)
        return;
    cJSON_AddStringToObject(p, "trace_id", trace_id);
    cJSON_AddNumberToObject(p, "state", state);
    char *params = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);
    if (!params)
        return;
    char *res = NULL;
    (void)trace_call("trace_end", params, &res);
    AIRY_FREE(params);
    AIRY_FREE(res);
}
