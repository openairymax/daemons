// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file test_gateway_cfg_cli.c
 * @brief 校验 Gateway CLI/YAML/key=value 单一参数表与优先级。
 */

#include "config/gw_cfg_table.h"
#include "gateway_d_internal.h"
#include "error.h"

#include <stdio.h>
#include <string.h>

static int g_fail;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            g_fail++;                                                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                                   \
        }                                                                                          \
    } while (0)

static void test_table(void)
{
    const gw_cfg_row_t *p = gw_cfg_by_arg('p');
    const gw_cfg_row_t *w = gw_cfg_by_arg('w');
    const gw_cfg_row_t *y = gw_cfg_by_yaml("gateway.protocols.websocket.port");
    CHECK(p && p->id == GW_CFG_HTTP_PORT, "http port row");
    CHECK(p && strcmp(p->yaml, "gateway.port") == 0, "http yaml key");
    CHECK(p && strcmp(p->kv, "http.port") == 0, "http kv key");
    CHECK(w && w->id == GW_CFG_WS_PORT, "ws port row");
    CHECK(y == w, "yaml resolves to ws row");
    CHECK(gw_cfg_by_kv("http.host") == gw_cfg_by_arg('h'), "host maps cli/kv");
    CHECK(gw_cfg_by_arg('z') == NULL, "unknown flag rejected");
    CHECK(gw_cfg_by_yaml("gateway.unknown") == NULL, "unknown yaml rejected");
}

static void test_cli(void)
{
    const char *path = "test_gateway_cfg_cli.tmp";
    gateway_service_config_t cfg;
    bool dz = false;
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL, "temp config");
    if (!fp)
        return;
    fputs("http.host=127.0.0.1\nhttp.port=1999\nws.port=2999\nhttp.enabled=1\n", fp);
    fclose(fp);

    char *argv[] = {"gateway_d", "-p", "2027", "-w", "2028", "-c", (char *)path, NULL};
    CHECK(gw_parse_args(7, argv, &cfg, &dz) == 0, "mixed flags parse");
    CHECK(cfg.http.port == 2027 && cfg.ws.port == 2028, "cli overrides file");
    CHECK(strcmp(cfg.http.host, "127.0.0.1") == 0, "file value kept");
    CHECK(cfg.enable_metrics, "default metrics source");
    CHECK(!dz, "daemonize default");

    char *rev[] = {"gateway_d", "-c", (char *)path, "-p", "2030", NULL};
    CHECK(gw_parse_args(5, rev, &cfg, &dz) == 0, "reordered parse");
    CHECK(cfg.http.port == 2030, "cli wins regardless of order");

    char *bad[] = {"gateway_d", "--bogus", NULL};
    CHECK(gw_parse_args(2, bad, &cfg, &dz) == AIRY_EINVAL,
          "unknown option usage code");
    char *bad_port[] = {"gateway_d", "-p", "/tmp", NULL};
    CHECK(gw_parse_args(3, bad_port, &cfg, &dz) == AIRY_EINVAL,
          "non numeric port usage code");
    char *missing[] = {"gateway_d", "-c", "missing.conf", NULL};
    CHECK(gw_parse_args(3, missing, &cfg, &dz) != 0, "missing config fails");
    remove(path);
}

static void test_yaml(void)
{
    const char *path = "test_gateway_cfg_yaml.tmp";
    const char *bad_path = "test_gateway_cfg_bad.tmp";
    gateway_service_config_t cfg;
    bool dz = false;
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL, "yaml temp config");
    if (!fp)
        return;
    fputs("# gateway shipped shape\n"
          "gateway:\n"
          "  bind_address: \"127.0.0.1\"\n"
          "  port: \"${AIRY_TEST_GW_PORT_UNSET_9F3C:-2055}\"\n"
          "  protocols:\n"
          "    http:\n"
          "      enabled: true\n"
          "      max_request_size_mb: 3\n"
          "      read_timeout_ms: 12345\n"
          "    websocket:\n"
          "      port: 2056\n"
          "      max_message_size_mb: 2\n"
          "    stdio:\n"
          "      enabled: true\n"
          "  observability:\n"
          "    metrics:\n"
          "      enabled: false\n"
          "    tracing:\n"
          "      enabled: true\n"
          "  shutdown_timeout_ms: 6000\n",
          fp);
    fclose(fp);

    char *argv[] = {"gateway_d", "-c", (char *)path, NULL};
    CHECK(gw_parse_args(3, argv, &cfg, &dz) == 0, "yaml config parse");
    CHECK(strcmp(cfg.http.host, "127.0.0.1") == 0, "yaml host");
    CHECK(cfg.http.port == 2055, "yaml env default port");
    CHECK(cfg.http.max_request_size == 3 * 1048576, "yaml mb scale");
    CHECK(cfg.http.timeout_ms == 12345, "yaml read timeout");
    CHECK(cfg.ws.port == 2056 && cfg.ws.max_request_size == 2 * 1048576, "yaml ws");
    CHECK(cfg.stdio.enabled, "yaml stdio enabled");
    CHECK(!cfg.enable_metrics && cfg.enable_tracing, "yaml observability");
    CHECK(cfg.shutdown_timeout_ms == 6000, "yaml shutdown timeout");

    fp = fopen(bad_path, "wb");
    CHECK(fp != NULL, "bad yaml temp");
    if (fp) {
        fputs("gateway:\n  port: /tmp\n", fp);
        fclose(fp);
        char *bad[] = {"gateway_d", "-c", (char *)bad_path, NULL};
        CHECK(gw_parse_args(3, bad, &cfg, &dz) == AIRY_EINVAL, "invalid yaml fails fast");
        remove(bad_path);
    }
    remove(path);
}

int main(void)
{
    test_table();
    test_cli();
    test_yaml();
    if (g_fail) {
        printf("test_gateway_cfg_cli: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("=== test_gateway_cfg_cli OK ===\n");
    return 0;
}
