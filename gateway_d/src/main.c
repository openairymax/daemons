// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file main.c
 * @brief Gateway daemon 装配骨架：装配序与主循环单点可见。
 *
 * 策略块（平台启动/信号/Phase 2 接线/协议栈/SD 公告/健康上报/全进程拆除）
 * 在 gw_boot.c。
 * Conventions: ARCHITECTURAL_PRINCIPLES.md E-3..E-6 (resource determinism,
 * cross-platform, SVC_LOG_*, AIRY_ERR_*).
 */

#include "atomic_compat.h"

#include "gateway_service.h"
#include "gateway_dispatch_handler.h"
#include "gateway_d_internal.h"
#include "logging.h"
#include "daemon_platform_ext.h"
#include "svc_logger.h"
#include "error.h"

#include "gateway_protocol_router.h"

#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h> /* getpid() after daemonize */
#endif

static gateway_service_t g_service = NULL;
static atomic_int g_running = 1;
static gateway_dispatch_ctx_t *g_biz_ctx = NULL;
static gateway_dispatch_entry_ctx_t g_entry_ctx;
static gw_proto_router_t *g_proto_router = NULL;

/* 主循环：服务意外停止即失败退出；信号正常关停返回成功。 */
static int gw_wait_loop(void)
{
    while (atomic_load_explicit(&g_running, memory_order_acquire)) {
        if (!gateway_service_is_running(g_service)) {
            SVC_LOG_WARN("Gateway service stopped unexpectedly");
            return EXIT_FAILURE;
        }
        airy_sleep_ms(1000);
        gw_health_tick(g_service);
    }
    return EXIT_SUCCESS;
}

int main(int argc, char *argv[])
{
    gateway_service_config_t config;
    bool daemonize = false;
    bool started = false;
    int rc = EXIT_FAILURE;

    airy_sock_init();

    /* 解析与守护化分离：fork 先于一切线程创建（fork 只复制调用线程，
     * 锁继承会让子进程在清理路径永久阻塞）。 */
    int prc = gw_parse_args(argc, argv, &config, &daemonize);
    if (prc != 0) {
        airy_sock_cleanup();
        return prc == AIRY_ERR_NEG(AIRY_ERR_INVALID_PARAM) ? 2 : EXIT_FAILURE;
    }

#ifndef _WIN32
    if (daemonize && gw_daemonize() != 0) {
        airy_sock_cleanup();
        return EXIT_FAILURE;
    }
#endif

    gw_sig_install(&g_running);

    log_init(NULL);
    atexit(log_cleanup);

#ifndef _WIN32
    if (daemonize) {
        SVC_LOG_INFO("Gateway daemonized (pid=%ld)", (long)getpid());
    }
#endif

    if (gw_plat_boot() != 0) {
        airy_sock_cleanup();
        return EXIT_FAILURE;
    }

    SVC_LOG_INFO("Gateway service starting...");

    if (gw_service_bringup(&g_service, &config, &g_biz_ctx, &g_proto_router, &g_entry_ctx,
                           &started) != 0)
        goto fail;

    gw_sd_announce(g_service);
    rc = gw_wait_loop();

fail: /* early-start failures fall through with started=false */
    gw_teardown(g_service, g_proto_router, g_biz_ctx, started);
    return rc;
}
