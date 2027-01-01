// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file gw_cli.c
 * @brief gateway_d CLI 域：usage 与命令行参数解析（装配分层归 main.c）。
 */

#include "gateway_d_internal.h"
#include "config/gw_cfg_table.h"

#include "airy_defaults.h"
#include "airy_memory.h"
#include "error.h"
#include "svc_logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>    /* open /dev/null (daemonize) */
#include <sys/stat.h> /* umask */
#include <unistd.h>
#endif

static void print_usage(FILE *out, const char *prog)
{
    char buf[256];
    fputs("AgentRT Gateway Daemon\n", out);
    snprintf(buf, sizeof(buf), "Usage: %s [options]\n\n", prog);
    fputs(buf, out);
    fputs("Options:\n", out);
    fputs("  -c <config>   Configuration file path\n", out);
    fputs("  -h <host>     HTTP gateway host (default: 0.0.0.0)\n", out);
    snprintf(buf, sizeof(buf), "  -p <port>     HTTP gateway port (default: %d)\n",
             AIRY_PORT_GATEWAY_HTTP);
    fputs(buf, out);
    snprintf(buf, sizeof(buf), "  -w <port>     WebSocket gateway port (default: %d)\n",
             AIRY_PORT_GATEWAY_WS);
    fputs(buf, out);
    fputs("  -s            Enable stdio gateway\n", out);
    fputs("  -d            Run as daemon (Unix only)\n", out);
    fputs("  -v            Enable metrics reporting (default: on)\n", out);
    fputs("  --help        Show this help\n", out);
    fputs("\nExamples:\n", out);
    snprintf(buf, sizeof(buf), "  %s -h 127.0.0.1 -p %d\n", prog, AIRY_PORT_GATEWAY_HTTP);
    fputs(buf, out);
    snprintf(buf, sizeof(buf), "  %s -c /etc/agentrt/gateway.conf\n", prog);
    fputs(buf, out);
}

typedef struct {
    const gw_cfg_row_t *row;
    const char *val;
} gw_override_t;

static int gw_usage(const char *prog, const char *opt)
{
    SVC_LOG_ERROR("Unknown or invalid option: %s", opt);
    print_usage(stderr, prog);
    return AIRY_ERR_NEG(AIRY_ERR_INVALID_PARAM);
}

static int gw_arg_kind(const char *arg, const gw_cfg_row_t **row)
{
    if (!arg || arg[0] != '-' || !arg[1] || arg[2] || arg[1] == '-')
        return 0;
    *row = gw_cfg_by_arg(arg[1]);
    return *row ? 1 : -1;
}

static int gw_collect(int argc, char *argv[], const char **cfg_path, bool *daemonize,
                      gw_override_t *ov, size_t *ov_count)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) {
            print_usage(stdout, argv[0]);
            exit(0);
        }
        if ((strcmp(argv[i], "--manager") == 0 || strcmp(argv[i], "-c") == 0) &&
            i + 1 < argc) {
            if (argv[i][1] == 'c')
                *cfg_path = argv[i + 1];
            i++;
            continue;
        }
        if (strcmp(argv[i], "-d") == 0) {
#ifndef _WIN32
            if (daemonize)
                *daemonize = true;
#else
            SVC_LOG_WARN("-d not supported on Windows");
#endif
            continue;
        }
        const gw_cfg_row_t *row = NULL;
        int kind = gw_arg_kind(argv[i], &row);
        if (kind <= 0)
            return gw_usage(argv[0], argv[i]);
        bool need = strchr("hpw", row->arg) != NULL;
        if (need && i + 1 >= argc)
            return gw_usage(argv[0], argv[i]);
        const char *val = need ? argv[++i] : "true";
        if (*ov_count < 16) {
            ov[*ov_count].row = row;
            ov[*ov_count].val = val;
            (*ov_count)++;
        }
    }
    return 0;
}

int gw_parse_args(int argc, char *argv[], gateway_service_config_t *config,
                  bool *daemonize)
{
    gw_override_t ov[16];
    size_t ov_count = 0;
    const char *cfg_path = NULL;

    gateway_service_get_default_config(config);
    if (daemonize)
        *daemonize = false;
    int rc = gw_collect(argc, argv, &cfg_path, daemonize, ov, &ov_count);
    if (rc != 0)
        return rc;
    if (cfg_path) {
        airy_err_t err = gateway_service_load_config(config, cfg_path);
        if (err != AIRY_SUCCESS) {
            SVC_LOG_ERROR("Failed to load config: %s", cfg_path);
            return err;
        }
    }
    for (size_t i = 0; i < ov_count; i++) {
        if (!gw_cfg_set(config, ov[i].row, ov[i].val))
            return gw_usage(argv[0], ov[i].val);
    }
    return 0;
}

#ifndef _WIN32
int gw_daemonize(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        SVC_LOG_ERROR("Failed to fork");
        AIRY_ERROR(AIRY_ERR_UNKNOWN, "fork failed when daemonizing");
    }
    if (pid > 0)
        exit(0); /* 父进程退出，子进程继续守护运行 */

    if (setsid() < 0)
        SVC_LOG_WARN("setsid() failed during daemonize");
    umask(022);
    if (chdir("/") != 0)
        SVC_LOG_ERROR("chdir(\"/\") failed during daemonize");
    /* 标准流重定向到 /dev/null 而非 fclose：fclose 后 stdio/日志再写已关闭
     * 的流是 UB（fd 可能被后续 socket 复用） */
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        if (dup2(devnull, STDIN_FILENO) < 0 || dup2(devnull, STDOUT_FILENO) < 0 ||
            dup2(devnull, STDERR_FILENO) < 0) {
            close(devnull);
            AIRY_ERROR(AIRY_ERR_IO, "dup2 /dev/null failed when daemonizing");
        }
        if (devnull > STDERR_FILENO)
            close(devnull);
    }
    return 0;
}
#endif /* !_WIN32 */
