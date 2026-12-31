/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file plugin_internal.h
 * @brief 插件注册表在进程内的共享面。
 *
 * 注册表节点、全局注册表与按名检索只在本目录的两个编译单元之间共享：
 * plugin_service.c 变更注册表（装载、卸载、启停、执行），plugin_query.c
 * 只读投影（元数据、状态、计数、清单）。节点结构不进安装面，也不对
 * 守护进程外部暴露；新增查询请落在投影侧，不要回到变更侧。
 */

#ifndef AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_INTERNAL_H
#define AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_INTERNAL_H

#include "plugin_service.h"
#include "sync.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct plugin_node {
    plugin_descriptor_t desc;
    plugin_stats_t stats;
    uint64_t load_time_ns;
    struct plugin_node *next;
    _Atomic unsigned refs;
    _Atomic bool unloaded;
    _Atomic bool torn;
} plugin_node_t;

typedef struct {
    plugin_node_t *head;
    size_t count;
    sync_rwlock_t rwlock;
    bool initialized;
} plugin_registry_t;

extern plugin_registry_t g_plugin_registry;

/* 返回的节点只在持有 g_plugin_registry.rwlock 期间有效：调用方先取锁
 * （读锁或写锁），再解引用。 */
plugin_node_t *plg_node_find(const char *name);
void plg_hold(plugin_node_t *node);
void plg_drop(plugin_node_t *node);

#endif /* AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_INTERNAL_H */
