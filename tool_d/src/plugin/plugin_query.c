/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file plugin_query.c
 * @brief 插件注册表的只读投影面。
 *
 * 元数据、状态、计数与清单四个读口只解引用注册表、不改注册表：读锁内
 * 取值、锁外返回。与 plugin_service.c 的变更面分开后，查询增补不会再
 * 推动装载/卸载状态机所在的文件变长。
 */

#include "plugin_internal.h"
#include "error.h"
#include "airy_memory.h"
#include "platform_misc.h"

/* 运行中插件的 uptime 按「已累计 + 本次装载至今」现算，停机时由
 * plugin_service_stop 一次性结清。 */
int plugin_service_get_metadata(const char *name, plugin_metadata_t *metadata)
{
    if (!name || !metadata)
        return AIRY_ERR_INVALID_PARAM;

    sync_rwlock_read_lock_ex(g_plugin_registry.rwlock, NULL);
    plugin_node_t *node = plg_node_find(name);
    if (!node) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return AIRY_ERR_NOT_FOUND;
    }

    AIRY_MEMCPY(metadata, &node->desc.metadata, sizeof(plugin_metadata_t));
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
    return 0;
}

plugin_state_t plugin_service_get_state(const char *name)
{
    if (!name)
        return PLUGIN_STATE_UNLOADED;

    sync_rwlock_read_lock_ex(g_plugin_registry.rwlock, NULL);
    plugin_node_t *node = plg_node_find(name);
    plugin_state_t state = node ? node->desc.state : PLUGIN_STATE_UNLOADED;
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
    return state;
}

int plugin_service_get_stats(const char *name, plugin_stats_t *stats)
{
    if (!name || !stats)
        return AIRY_ERR_INVALID_PARAM;

    sync_rwlock_read_lock_ex(g_plugin_registry.rwlock, NULL);
    plugin_node_t *node = plg_node_find(name);
    if (!node) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return AIRY_ERR_NOT_FOUND;
    }

    AIRY_MEMCPY(stats, &node->stats, sizeof(plugin_stats_t));

    if (node->desc.state == PLUGIN_STATE_RUNNING) {
        stats->uptime_ns += airy_time_ns() - node->load_time_ns;
    }

    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
    return 0;
}

int plugin_service_get_daemon_stats(size_t *out_count, uint64_t *out_loads,
                                    uint64_t *out_errors)
{
    if (!out_count || !out_loads || !out_errors)
        return AIRY_ERR_INVALID_PARAM;

    sync_rwlock_read_lock_ex(g_plugin_registry.rwlock, NULL);
    size_t count = 0;
    uint64_t loads = 0, errors = 0;
    plugin_node_t *node = g_plugin_registry.head;
    while (node) {
        count++;
        loads += node->stats.load_count;
        errors += node->stats.error_count;
        node = node->next;
    }
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);

    *out_count = count;
    *out_loads = loads;
    *out_errors = errors;
    return 0;
}

int plugin_service_list(char ***names, size_t *count, int type_filter)
{
    if (!names || !count)
        return AIRY_ERR_INVALID_PARAM;

    sync_rwlock_read_lock_ex(g_plugin_registry.rwlock, NULL);

    size_t total = 0;
    plugin_node_t *node = g_plugin_registry.head;
    while (node) {
        if (type_filter < 0 || (int)node->desc.metadata.type == type_filter) {
            total++;
        }
        node = node->next;
    }

    char **name_array = (char **)AIRY_CALLOC(total, sizeof(char *));
    if (!name_array && total > 0) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    size_t idx = 0;
    node = g_plugin_registry.head;
    while (node && idx < total) {
        if (type_filter < 0 || (int)node->desc.metadata.type == type_filter) {
            name_array[idx] = AIRY_STRDUP(node->desc.metadata.name);
            idx++;
        }
        node = node->next;
    }

    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);

    *names = name_array;
    *count = total;
    return 0;
}
