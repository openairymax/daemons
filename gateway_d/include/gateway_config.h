/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file gateway_config.h
 * @brief Gateway 配置契约：传输通道配置类型与默认值/文件加载入口。
 *
 * 自 gateway_service.h 拆出的窄公共头（G13 扇入约束）：配置域只需
 * 配置类型与加载函数，不应拉入服务生命周期与业务分发的全部声明。
 */

#ifndef AIRY_RT_DAEMON_GATEWAY_CONFIG_H
#define AIRY_RT_DAEMON_GATEWAY_CONFIG_H

#include "svc_common.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif


/** @brief Gateway type enum. */
typedef enum {
    GATEWAY_DAEMON_TYPE_HTTP = 0,
    GATEWAY_DAEMON_TYPE_WS,
    GATEWAY_DAEMON_TYPE_STDIO
} gateway_daemon_type_t;

/** @brief Max length of a bind host string (covers IPv6 with zone). */
#define GATEWAY_HOST_MAX 128

/** @brief Single gateway config. */
typedef struct {
    gateway_daemon_type_t type;
    /* host 为定长内嵌缓冲：无堆所有权、无字面量/argv 指针混用，
     * 拷贝即值语义（bind 侧 fail-closed 收敛可直接改写）。 */
    char host[GATEWAY_HOST_MAX];
    uint16_t port;
    bool enabled;
    size_t max_request_size;
    uint32_t timeout_ms;
} gateway_daemon_config_t;

/** @brief Gateway service config. */
typedef struct {
    const char *name;
    const char *version;

    gateway_daemon_config_t http;
    gateway_daemon_config_t ws;
    gateway_daemon_config_t stdio;
    bool enable_metrics;
    bool enable_tracing;
    uint32_t shutdown_timeout_ms;
} gateway_service_config_t;


/**
 * @brief Load config from a config file.
 * @param[out] config Config output
 * @param[in] config_path Config file path
 * @return AIRY_SUCCESS on success
 */
AIRY_API airy_err_t gateway_service_load_config(gateway_service_config_t *config,
                                                const char *config_path);

/**
 * @brief Get the default config.
 * @param[out] config Config output
 */
AIRY_API void gateway_service_get_default_config(gateway_service_config_t *config);


#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_GATEWAY_CONFIG_H */
