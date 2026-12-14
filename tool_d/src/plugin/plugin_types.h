/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file plugin_types.h
 * @brief 插件描述域的纯类型面。
 *
 * 插件类型、状态、元数据、入口回调、描述符与统计只描述「插件是什么」，
 * 与「守护进程如何装载它」无关。装载/查询两面的编译单元与同级模块
 * （发现、权限）按需取本头，不再经 plugin_service.h 取得类型，
 * 使服务头的扇入不随模块数增长。
 */

#ifndef AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_TYPES_H
#define AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_TYPES_H

#include "airy_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

AIRY_ABI_BEGIN


typedef enum {
    PLUGIN_TYPE_TOOL_PROVIDER = 0,
    PLUGIN_TYPE_PROTOCOL_ADAPTER = 1,
    PLUGIN_TYPE_MEMORY_PROVIDER = 2,
    PLUGIN_TYPE_HOOK_EXTENSION = 3,
    PLUGIN_TYPE_COUNT = 4
} plugin_type_t;


typedef enum {
    PLUGIN_STATE_UNLOADED = 0,
    PLUGIN_STATE_LOADED = 1,
    PLUGIN_STATE_INITIALIZED = 2,
    PLUGIN_STATE_RUNNING = 3,
    PLUGIN_STATE_ERROR = 4,
    PLUGIN_STATE_DISABLED = 5,
    PLUGIN_STATE_STARTING = 6
} plugin_state_t;


typedef struct {
    char name[64];
    char version[32];
    char author[64];
    char description[256];
    plugin_type_t type;
    uint32_t api_version;
    uint32_t min_airy_version;
} plugin_metadata_t;


/**
 * @brief Plugin-init callback.
 * @param config_path Config file path
 * @param user_data   User-data output
 * @return 0 on success, non-zero on failure
 */
typedef int (*plugin_init_fn)(const char *config_path, void **user_data);

/**
 * @brief Plugin-destroy callback.
 * @param user_data User data
 */
typedef void (*plugin_destroy_fn)(void *user_data);

/**
 * @brief Plugin-start callback.
 * @param user_data User data
 * @return 0 on success, non-zero on failure
 */
typedef int (*plugin_start_fn)(void *user_data);

/**
 * @brief Plugin-stop callback.
 * @param user_data User data
 * @return 0 on success, non-zero on failure
 */
typedef int (*plugin_stop_fn)(void *user_data);


typedef struct {
    plugin_metadata_t metadata;
    plugin_init_fn init;
    plugin_destroy_fn destroy;
    plugin_start_fn start;
    plugin_stop_fn stop;
    void *handle;
    void *user_data;
    plugin_state_t state;
    char config_path[256];
    char library_path[256];
} plugin_descriptor_t;


typedef struct {
    uint64_t load_count;
    uint64_t error_count;
    uint64_t uptime_ns;
} plugin_stats_t;

AIRY_ABI_END

#endif /* AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_TYPES_H */
