// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file network_common_internal.h
 * @brief Network module internal shared definitions: connection/connection
 * pool structs and cross-file helper declarations.
 *
 * 平台底屏（系统套接字头与 Winsock 初始化声明）见 network_prelude.h；
 * common/dns/http/pool/io 五个翻译单元各自只引本头，共享连接/池结构与
 * 跨文件辅助声明。
 */

#ifndef AIRY_NETWORK_COMMON_INTERNAL_H
#define AIRY_NETWORK_COMMON_INTERNAL_H

#include "network_prelude.h"

#include "airy_memory.h"
#include "network_common.h"

struct network_connection {
    network_config_t config;
    network_status_t status;
    char error_msg[256];
    network_event_callback_t event_cb;
    void *event_user_data;
    network_stats_t stats;
#ifdef _WIN32
    SOCKET sock;
#else
    int fd;
#endif
    struct sockaddr_in addr;
};

struct network_pool {
    network_config_t base_config;
    size_t max_size;
    size_t current_size;
    struct network_connection **connections;
};

void set_nonblocking_mode(void *handle);

void set_socket_timeout(void *handle, int timeout_ms, int is_recv);

int af_to_native(network_af_t af);

int socktype_to_native(network_sock_type_t st);

#endif /* AIRY_NETWORK_COMMON_INTERNAL_H */
