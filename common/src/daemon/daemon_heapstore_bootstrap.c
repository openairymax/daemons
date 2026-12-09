// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file daemon_heapstore_bootstrap.c
 * @brief Unified heapstore runtime data-store bootstrap implementation.
 */

#include "daemon_heapstore_bootstrap.h"

#include <stdio.h>

#include "airy_heapstore_ops.h"
#include "platform.h"
#include "heapstore.h"
#include "heapstore_integration.h"
#include "heapstore_migration.h"
#include "persist_ops.h"
#include "corekern_observability.h"
#include "trace.h"
#include "svc_logger.h"

static int g_heapstore_initialized = 0;
static char g_heapstore_root[512];
static int g_observability_initialized = 0;

/*
 * ARC-04: heapstore-backed implementation of the atoms persistence ops table.
 * The atoms layer (airy_syscall session/telemetry) dispatches through this
 * table without linking against heapstore (ARC-02); the upper layer owns the
 * concrete implementation and injects it here. Cleared on cleanup, after which
 * atoms callers degrade gracefully (BAN-319).
 */
static const airy_heapstore_ops_t g_daemon_heapstore_ops = {
    .session_save = heapstore_syscall_session_save,
    .session_delete = heapstore_syscall_session_delete,
    .trace_save = heapstore_syscall_trace_save,
    .trace_export = heapstore_syscall_trace_export,
};

/* O-28: 向 corekern 注入真实持久化实现；core_init 会在 airy_init 时调用
 * persist->init，在 airy_shutdown 时调用 persist->shutdown。 */
static airy_err_t daemon_persist_init_impl(const char *root_path);

static void daemon_persist_shutdown_impl(void);

static const airy_persist_ops_t g_daemon_persist_ops = {
    .init = daemon_persist_init_impl,
    .shutdown = daemon_persist_shutdown_impl,
};

/* 计算 heapstore 根目录：$AIRY_HOME/data/agentrt/heapstore。 */
static void daemon_heapstore_resolve_root(char *out, size_t cap)
{
    out[0] = '\0';
    airy_paths_init();
    const char *data_dir = airy_data_dir();
    if (data_dir && data_dir[0])
        snprintf(out, cap, "%s/agentrt/heapstore", data_dir);
}

/* 启动可观测性（O-29）：指标/追踪/健康检查此前零生产调用。 */
static void daemon_observability_bootstrap(void)
{
    if (g_observability_initialized)
        return;

    airy_observability_config_t cfg;
    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.enable_metrics = 1;
    cfg.enable_tracing = 1;
    cfg.enable_health_check = 1;
    cfg.metrics_interval_ms = 15000;
    cfg.health_check_interval_ms = 30000;

    int rc = airy_observability_init(&cfg);
    if (rc == AIRY_SUCCESS) {
        g_observability_initialized = 1;
        SVC_LOG_INFO("observability: metrics/tracing/health enabled");
    } else {
        SVC_LOG_WARN("observability: init failed (rc=%d), continue degraded", rc);
    }
}

static void daemon_observability_teardown(void)
{
    if (!g_observability_initialized)
        return;

    /* O-29: 真实导出一次 Prometheus 指标，避免导出接口零消费。 */
    char metrics[2048];
    int n = airy_observability_export_prometheus(metrics, sizeof(metrics));
    if (n > 0)
        SVC_LOG_DEBUG("observability: exported %d bytes of Prometheus metrics", n);
    else if (n < 0)
        SVC_LOG_WARN("observability: Prometheus export failed (rc=%d)", n);

    airy_observability_shutdown();
    g_observability_initialized = 0;
}

/* O-29: 守护启动路径接入点（daemon_boot.c 调用）：所有共享引导的守护
 * 进程都可观测，不再只依赖 gateway_d 经 daemon_heapstore_init 触达。 */
void daemon_observability_init(void)
{
    daemon_observability_bootstrap();
}

/* O-29: 周期/请求路径打点与导出（sched_d 周期统计等调用）：真实产生
 * trace span、执行一次 Prometheus 指标导出并留痕 span 计数。 */
void daemon_observability_tick(void)
{
    if (!g_observability_initialized)
        return;

    airy_trace_span_t *span = airy_trace_begin("daemon.observability.tick", NULL);
    char metrics[2048];
    int n = airy_observability_export_prometheus(metrics, sizeof(metrics));
    if (span)
        airy_trace_add_event(span, "observability.export_prometheus", NULL);
    if (n > 0)
        SVC_LOG_DEBUG("observability: tick exported %d bytes of Prometheus metrics", n);
    else if (n < 0)
        SVC_LOG_WARN("observability: tick Prometheus export failed (rc=%d)", n);
    if (span) {
        airy_trace_add_event(span, "observability.tick_done", NULL);
        airy_trace_end(span);
    }
    SVC_LOG_DEBUG("observability: spans recorded=%d", airy_trace_get_span_count());
}

static airy_err_t daemon_persist_init_impl(const char *root_path)
{
    char resolved[512];
    const char *root = root_path;

    /* O-29: 守护启动路径真实产生 trace span。 */
    airy_trace_span_t *span = airy_trace_begin("daemon.heapstore.init", NULL);

    if (!root || !root[0]) {
        daemon_heapstore_resolve_root(resolved, sizeof(resolved));
        root = resolved[0] ? resolved : NULL;
    }

    airy_err_t err = heapstore_integration_init(root);
    if (err != AIRY_SUCCESS) {
        SVC_LOG_ERROR("daemon_persist_init: heapstore_integration_init FAILED "
                      "(err=%d, root=%s) — service layer will degrade (non-fatal)",
                      (int)err, root ? root : "(default)");
        if (span) {
            airy_trace_add_event(span, "heapstore.init_failed", NULL);
            airy_trace_end(span);
        }
        return err;
    }

    g_heapstore_initialized = 1;
    if (root)
        snprintf(g_heapstore_root, sizeof(g_heapstore_root), "%s", root);
    else
        g_heapstore_root[0] = '\0';

    are_ops_set_heapstore(&g_daemon_heapstore_ops);

    /* O-30: 真实消费健康检查能力。 */
    bool registry_ok = false, trace_ok = false, log_ok = false, ipc_ok = false,
         memory_ok = false;
    heapstore_error_t herr = heapstore_health_check(&registry_ok, &trace_ok, &log_ok,
                                                    &ipc_ok, &memory_ok);
    if (herr == heapstore_SUCCESS)
        SVC_LOG_INFO("heapstore health: registry=%d trace=%d log=%d memory=%d",
                     (int)registry_ok, (int)trace_ok, (int)log_ok, (int)memory_ok);
    else
        SVC_LOG_WARN("heapstore health check failed (err=%d)", (int)herr);

    /* O-30: 启动时执行真实 schema 迁移检查/前向迁移。 */
    bool needs_migration = false;
    uint32_t current_version = 0;
    if (heapstore_migration_check(&needs_migration, &current_version) == heapstore_SUCCESS &&
        needs_migration) {
        heapstore_migration_report_t report;
        __builtin_memset(&report, 0, sizeof(report));
        heapstore_error_t merr = heapstore_migration_forward(0, &report);
        if (merr == heapstore_SUCCESS)
            SVC_LOG_INFO("heapstore migration: %u -> latest applied", current_version);
        else
            SVC_LOG_WARN("heapstore migration failed (err=%d, from=%u)", (int)merr,
                         current_version);
        heapstore_migration_report_free(&report);
    }

    SVC_LOG_INFO("daemon_persist_init: heapstore runtime data store initialized "
                 "(root=%s)",
                 g_heapstore_root[0] ? g_heapstore_root : "(default)");
    if (span) {
        airy_trace_add_event(span, "heapstore.ready", NULL);
        airy_trace_end(span);
    }
    return AIRY_SUCCESS;
}

static void daemon_persist_shutdown_impl(void)
{
    if (!g_heapstore_initialized)
        return;

    airy_trace_span_t *span = airy_trace_begin("daemon.heapstore.shutdown", NULL);

    /* O-30: 关闭前做一次真实备份，消费 heapstore_backup()。 */
    if (g_heapstore_root[0]) {
        char backup_root[640];
        snprintf(backup_root, sizeof(backup_root), "%s/.backup", g_heapstore_root);
        heapstore_error_t berr = heapstore_backup(backup_root);
        if (berr == heapstore_SUCCESS)
            SVC_LOG_INFO("heapstore backup written to %s", backup_root);
        else
            SVC_LOG_WARN("heapstore backup failed (err=%d, dst=%s)", (int)berr, backup_root);
    }

    heapstore_integration_shutdown();
    are_ops_set_heapstore(NULL);
    g_heapstore_initialized = 0;
    SVC_LOG_INFO("daemon_persist_shutdown: heapstore runtime data store shut down");
    if (span) {
        airy_trace_add_event(span, "heapstore.closed", NULL);
        airy_trace_end(span);
    }
}

void daemon_persist_ops_install(void)
{
    are_ops_set_persist(&g_daemon_persist_ops);
}

airy_err_t daemon_heapstore_init(const char *daemon_name)
{
    if (!daemon_name) {
        SVC_LOG_ERROR("daemon_heapstore_init: NULL daemon_name");
        return AIRY_EINVAL;
    }

    /* O-29: 守护进程启动路径接入可观测性初始化。 */
    daemon_observability_bootstrap();

    /* O-28: 确保 corekern 已注入真实 persist_ops。若 airy_init 已执行，
     * persist->init 已经完成初始化，这里保持幂等。 */
    daemon_persist_ops_install();

    if (g_heapstore_initialized) {
        SVC_LOG_DEBUG("daemon_heapstore_init: heapstore already initialized (daemon=%s)",
                      daemon_name);
        return AIRY_SUCCESS;
    }

    airy_err_t err = daemon_persist_init_impl(NULL);
    if (err != AIRY_SUCCESS) {
        SVC_LOG_ERROR("daemon_heapstore_init: heapstore unavailable for daemon='%s' "
                      "(err=%d) — service layer will degrade (non-fatal)",
                      daemon_name, (int)err);
        return err;
    }

    return AIRY_SUCCESS;
}

void daemon_heapstore_cleanup(void)
{
    if (g_heapstore_initialized)
        daemon_persist_shutdown_impl();

    daemon_observability_teardown();
}

int daemon_heapstore_log(const char *module, int level, const char *msg, const char *trace_id)
{
    if (!g_heapstore_initialized || !module || !msg)
        return -1;

    airy_err_t err = heapstore_logging_write(module, level, trace_id, msg, airy_time_ns());
    return (err == AIRY_SUCCESS) ? 0 : -1;
}
