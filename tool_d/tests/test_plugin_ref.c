// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_plugin_ref.c
 * @brief B6-04：插件卸载在有在途引用时延后释放句柄。
 */

#include "plugin/plugin_internal.h"
#include "task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_stopped;
static int g_destroyed;

static int stop_cb(void *user_data)
{
    (void)user_data;
    g_stopped++;
    return 0;
}

static void destroy_cb(void *user_data)
{
    (void)user_data;
    g_destroyed++;
}

static plugin_node_t *make_node(const char *name)
{
    plugin_node_t *node = calloc(1, sizeof(*node));
    assert(node != NULL);
    strncpy(node->desc.metadata.name, name, sizeof(node->desc.metadata.name) - 1);
    node->desc.state = PLUGIN_STATE_RUNNING;
    node->desc.stop = stop_cb;
    node->desc.destroy = destroy_cb;
    atomic_init(&node->refs, 1);
    atomic_init(&node->unloaded, false);
    atomic_init(&node->torn, false);
    node->next = g_plugin_registry.head;
    g_plugin_registry.head = node;
    g_plugin_registry.count++;
    return node;
}

static void *drop_worker(void *arg)
{
    plg_drop((plugin_node_t *)arg);
    return NULL;
}

int main(void)
{
    printf("=== B6-04 plugin deferred unload ===\n");
    assert(plugin_service_load("/nonexistent/plugin.so", NULL, NULL) != 0);

    plugin_node_t *node = make_node("deferred");
    assert(plugin_service_unload("deferred") == 0);
    assert(g_stopped == 0 && g_destroyed == 0);
    assert(g_plugin_registry.count == 0);
    plg_drop(node);
    assert(g_stopped == 1 && g_destroyed == 1);

    for (int i = 0; i < 100; i++) {
        node = make_node("racing");
        airy_thread_t th;
        assert(airy_thread_create(&th, drop_worker, node) == 0);
        assert(plugin_service_unload("racing") == 0);
        assert(airy_thread_join(th, NULL) == 0);
    }
    assert(g_stopped == 101 && g_destroyed == 101);
    printf("PASSED (deferred teardown once under concurrent unload)\n");
    return 0;
}
