/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc.c
 * @brief tool_d 机制层-策略层适配（gen5 装配的策略挂点）。
 *
 * tool 服务单例 + 生命周期五钩子。可配置户：端点基线取自生成头常量
 * （TOOL_D_SOCKET_UNIX/WIN、TOOL_D_TCP_PORT），端点族委托 daemon_cfg_file
 * 机制件（daemon_ep_load/free/apply，纯端点户无策略键）。插件执行域
 * （dlopen）随迁 tool_d，权限/发现/扫描加载在本进程内初始化，生命周期
 * 由本文件承载；业务逻辑在 tool_service_*.c / builtin*.c 与 tool_rpc.c。
 */

#include "platform.h"
#include "airy_budget.h"
#include "plugin/plugin_rpc.h"
#include "rpc/skill_rpc.h"
#include "svc_logger.h"
#include "svc_tool_d.h"
#include "tool_d_internal.h"

#include "daemon_cfg_file.h"
#include "daemon_event_driver.h"
#include "rpc/tool_service_internal.h"

tool_service_t *g_service = NULL;
tooljob_t *g_jobs = NULL;

/* 作业执行适配：作业线程只借用服务句柄，单一执行入口仍是
 * tool_service_execute（权限/审批/审计不在作业层复制）。 */
static int job_execute(void *ctx, const tool_execute_request_t *req, tool_result_t **out)
{
    if (!ctx)
        return AIRY_ERR_STATE_ERROR;
    return tool_service_execute((tool_service_t *)ctx, req, out);
}

/* 执行面 worker 数配置（社区反馈③ config 旋钮）：daemon 段 max_workers
 * 策略键，ep_load 的 keys 回调提取；0 = 未配置（executor_pool 按内置
 * 默认 2 起池）。env AIRY_TOOL_EXEC_WORKERS 仍具更高优先级。
 * 定义在 rpc/service.c（机制侧消费点），本件只做策略侧赋值。 */

static void cfg_keys(const cJSON *root, void *user)
{
    (void)user;
    cJSON *item = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "daemon"), "max_workers");
    if (cJSON_IsNumber(item) && item->valuedouble >= 1 && item->valuedouble <= 8)
        g_tool_max_workers = (int)item->valuedouble;
}

/* D8 工具可用性探测周期：2s，确保 daemon 退出后 5s 内工具可见性收敛。 */
#define TOOL_AVAIL_INTERVAL_MS 2000

/* 可用性视图单例与线程池借用句柄：视图所有权归 tool_service，本件只持
 * 引用做周期探测（服务销毁时随 service 释放，故此处只置 NULL 不 free）。 */
static tool_avail_t *g_avail = NULL;
static thread_pool_t *g_avail_pool = NULL;

static void avail_poll_task(void *arg)
{
    (void)arg;
    tool_avail_poll(g_avail);
}

/* 周期定时器回调（事件循环线程）：只做一次 offload，绝不在事件循环内
 * 做 connect；线程池不可用时降级为就地探测（本地 connect 微秒级）。 */
static void avail_tick(airy_event_loop_t *loop, uint64_t timer_id, void *user_data)
{
    (void)loop;
    (void)timer_id;
    (void)user_data;

    if (!g_avail)
        return;

    if (g_avail_pool) {
        if (thread_pool_submit(g_avail_pool, avail_poll_task, NULL) != 0)
            SVC_LOG_WARN("C-L06: TOOL-AVAIL: probe offload rejected, skipping this round");
        return;
    }
    avail_poll_task(NULL);
}

static void ep_load(const char *config_path)
{
    daemon_ep_load(daemon_ep_slot(), config_path, TOOL_D_SOCKET_UNIX, TOOL_D_SOCKET_WIN,
                   TOOL_D_TCP_PORT, cfg_keys, NULL);
    if (g_tool_max_workers)
        SVC_LOG_INFO("executor_pool: config daemon.max_workers=%d", g_tool_max_workers);
}

int svc_prepare(const char *config_path)
{
    ep_load(config_path);

    /* 插件执行域（dlopen）随迁 tool_d：初始化失败降级为 WARN，
     * 不阻断工具注册表主面。 */
    if (plugin_rpc_init() != 0)
        SVC_LOG_WARN("plugin_rpc_init failed, plugin.* unavailable");

    g_service = tool_service_create(config_path ? config_path
                                                : "agentrt/manager/service/tool_d/tool.yaml");
    if (!g_service) {
        SVC_LOG_ERROR("Failed to create tool service");
        return -1;
    }
    SVC_LOG_INFO("tool service started");
    g_jobs = tooljob_new(NULL, job_execute, g_service);
    if (!g_jobs)
        SVC_LOG_WARN("tool job store unavailable, tool.submit/poll/cancel disabled");
    airy_budget_log("tool_d");
    return 0;
}

int svc_activate(daemon_event_driver_t *driver, daemon_bootstrap_sd_t *bsd)
{
    (void)bsd;

    g_avail = tool_service_avail(g_service);
    if (!g_avail) {
        SVC_LOG_ERROR("C-L06: TOOL-AVAIL: view unavailable, exposure filtering disabled");
        return 0;
    }

    g_avail_pool = daemon_event_driver_get_pool(driver);

    /* 首轮同步探测：AF_UNIX connect 为本地微秒级，关闭"先暴露后探测"窗口 */
    tool_avail_poll(g_avail);
    daemon_event_driver_add_timer(driver, TOOL_AVAIL_INTERVAL_MS, avail_tick, NULL);
    SVC_LOG_INFO("C-L06: TOOL-AVAIL: probe timer registered (interval=%dms)",
                 TOOL_AVAIL_INTERVAL_MS);
    return 0;
}

void svc_destroy(void)
{
    /* 作业线程借用 g_service，必须先收尾再销毁服务（超时则放弃等待，
     * 随进程退出终止）。 */
    if (g_service && tool_service_shutdown(g_service, 5000) != 0)
        SVC_LOG_WARN("executor pool: in-flight jobs remain after grace");
    if (g_jobs) {
        if (tooljob_drain(g_jobs, 2000) != 0)
            SVC_LOG_WARN("tool job store: running jobs still active at shutdown");
        tooljob_free(g_jobs);
        g_jobs = NULL;
    }

    /* 可用性视图随 service 释放，本件只解引用（先于 service 置空，避免
     * 定时器在服务销毁后被回调访问悬垂句柄）。 */
    g_avail = NULL;
    g_avail_pool = NULL;

    /* 插件执行域随 tool_d 回收（幂等，可重入 fail_svc 路径） */
    plugin_rpc_fini();
    if (g_service) {
        tool_service_destroy(g_service);
        g_service = NULL;
    }
    daemon_ep_free(daemon_ep_slot());
}

/* 策略层附加装配挂点：plugin_* 方法族（dlopen 执行域）与 skill_* 方法族
 * （syscall 技能机制服务面）登记到 tool 命名空间（gateway plugin.* cap
 * 改路由到此）。 */
int svc_attach(void *dispatcher)
{
    if (plugin_rpc_reg(dispatcher) != 0)
        return -1;
    return skill_rpc_register(dispatcher);
}
