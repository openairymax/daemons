// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file gw_cfg_table.h
 * @brief Gateway 参数单一事实表：CLI/YAML/key=value 均按此表映射默认值。
 */

#ifndef GATEWAY_D_GW_CFG_TABLE_H
#define GATEWAY_D_GW_CFG_TABLE_H

#include "gateway_config.h"

typedef enum {
    GW_CFG_HTTP_HOST,
    GW_CFG_HTTP_PORT,
    GW_CFG_HTTP_ON,
    GW_CFG_HTTP_MAX,
    GW_CFG_HTTP_MS,
    GW_CFG_WS_HOST,
    GW_CFG_WS_PORT,
    GW_CFG_WS_ON,
    GW_CFG_WS_MAX,
    GW_CFG_WS_MS,
    GW_CFG_STDIO_ON,
    GW_CFG_STDIO_MAX,
    GW_CFG_STDIO_MS,
    GW_CFG_METRICS,
    GW_CFG_TRACING,
    GW_CFG_SHUTDOWN
} gw_cfg_id_t;

typedef struct {
    gw_cfg_id_t id;
    char arg;
    const char *yaml;
    const char *kv;
    const char *def;
    uint32_t scale;
} gw_cfg_row_t;

const gw_cfg_row_t *gw_cfg_by_arg(char arg);
const gw_cfg_row_t *gw_cfg_by_yaml(const char *key);
const gw_cfg_row_t *gw_cfg_by_kv(const char *key);
bool gw_cfg_set(gateway_service_config_t *cfg, const gw_cfg_row_t *row, const char *val);

#endif /* GATEWAY_D_GW_CFG_TABLE_H */
