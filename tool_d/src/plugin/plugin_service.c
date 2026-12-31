// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service.c
 * @brief P2.2: Plugin service implementation - dynamic load/unload and
 *        lifecycle management.
 *
 * Uses dlopen/dlsym to load dynamic-library plugins and manage their
 * lifecycle. Thread-safe registry supporting the 4 plugin types.
 *
 * Plugin entry-point convention:
 *   - plugin_metadata_fn()  -> returns plugin_metadata_t
 *   - plugin_init_fn()      -> initialize
 *   - plugin_destroy_fn()   -> destroy
 *   - plugin_start_fn()     -> start
 *   - plugin_stop_fn()      -> stop
 *
 */

#include "plugin_service.h"
#include "daemon_metric.h"
#include "plugin_internal.h"
/* P0.17 phase 2: service.c uses airy_dl_* daemon-specific functions, so
 * include daemon_platform_ext.h for their declarations (the commons
 * platform.h lacks them). */
#include "daemon_platform_ext.h"
#include "error.h"
#include "svc_logger.h"
#include "sync.h"
#include "airy_memory.h"

#include <stdio.h>
#include <string.h>

/* dlsym returns void* (object pointer) but plugin symbols are function
 * pointers. ISO C forbids direct function-pointer <-> object-pointer
 * conversion; the memcpy pattern avoids -Wpedantic warnings. This is the
 * POSIX-recommended way to obtain function pointers via dlsym (avoiding
 * undefined behavior). */
#define PLUGIN_DLSYM_FUNC(handle, name, fn_var)                        \
    do {                                                               \
        void *_plugin_sym = load_symbol((handle), (name));             \
        if (_plugin_sym) {                                             \
            AIRY_MEMCPY(&(fn_var), &_plugin_sym, sizeof(_plugin_sym)); \
        } else {                                                       \
            (fn_var) = NULL;                                           \
        }                                                              \
    } while (0)

plugin_registry_t g_plugin_registry;

plugin_node_t *plg_node_find(const char *name)
{
    if (!name)
        return NULL;
    plugin_node_t *node = g_plugin_registry.head;
    while (node) {
        if (strcmp(node->desc.metadata.name, name) == 0)
            return node;
        node = node->next;
    }
    return NULL;
}

static void plg_reap(plugin_node_t *node)
{
    if (atomic_load(&node->refs) != 0 || atomic_exchange(&node->torn, true))
        return;
    if (node->desc.state == PLUGIN_STATE_RUNNING && node->desc.stop)
        node->desc.stop(node->desc.user_data);
    if (node->desc.destroy)
        node->desc.destroy(node->desc.user_data);
    if (node->desc.handle)
        airy_dl_close(node->desc.handle);
    AIRY_FREE(node);
}

void plg_hold(plugin_node_t *node)
{
    if (node)
        atomic_fetch_add(&node->refs, 1);
}

void plg_drop(plugin_node_t *node)
{
    if (!node)
        return;
    atomic_fetch_sub(&node->refs, 1);
    if (atomic_load(&node->unloaded))
        plg_reap(node);
}

/**
 * @brief Load a symbol from the dynamic library
 */
static void *load_symbol(void *handle, const char *name)
{
    void *sym = airy_dl_sym(handle, name);
    if (!sym) {
        SVC_LOG_ERROR("P2.2: PluginD: Symbol not found: %s (%s)", name, airy_dl_error());
    }
    return sym;
}

/**
 * @brief Initialize the plugin registry
 */
static int registry_init(void)
{
    if (g_plugin_registry.initialized)
        return 0;

    AIRY_MEMSET(&g_plugin_registry, 0, sizeof(g_plugin_registry));
    if (sync_rwlock_create(&g_plugin_registry.rwlock, NULL) != 0)
        return AIRY_ERR_SYS_MUTEX;

    g_plugin_registry.initialized = true;
    return 0;
}

int plugin_service_load(const char *library_path, const char *config_path, const char **out_name)
{
    dm_metric_add("airy_plugin_lifecycle_total", 1.0, "count");
    if (!library_path)
        return AIRY_ERR_INVALID_PARAM;

    if (registry_init() != 0)
        return AIRY_ERR_GENERIC_FAIL;

    void *handle = airy_dl_open(library_path);
    if (!handle) {
        SVC_LOG_ERROR("P2.2: PluginD: dlopen failed: %s (%s)", library_path, airy_dl_error());
        return AIRY_ERR_GENERIC_FAIL;
    }

    typedef const plugin_metadata_t *(*metadata_fn_t)(void);
    metadata_fn_t get_metadata = NULL;
    PLUGIN_DLSYM_FUNC(handle, "plugin_get_metadata", get_metadata);
    if (!get_metadata) {
        airy_dl_close(handle);
        return AIRY_ERR_NOT_FOUND;
    }

    const plugin_metadata_t *metadata = get_metadata();
    if (!metadata || !metadata->name[0]) {
        SVC_LOG_ERROR("P2.2: PluginD: Invalid plugin metadata");
        airy_dl_close(handle);
        return AIRY_ERR_INVALID_PARAM;
    }

    sync_rwlock_write_lock_ex(g_plugin_registry.rwlock, NULL);
    if (plg_node_find(metadata->name)) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        SVC_LOG_WARN("P2.2: PluginD: Plugin already loaded: %s", metadata->name);
        airy_dl_close(handle);
        return AIRY_ERR_ALREADY_EXISTS;
    }
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);

    plugin_init_fn init_fn = NULL;
    plugin_destroy_fn destroy_fn = NULL;
    plugin_start_fn start_fn = NULL;
    plugin_stop_fn stop_fn = NULL;
    PLUGIN_DLSYM_FUNC(handle, "plugin_init", init_fn);
    PLUGIN_DLSYM_FUNC(handle, "plugin_destroy", destroy_fn);
    PLUGIN_DLSYM_FUNC(handle, "plugin_start", start_fn);
    PLUGIN_DLSYM_FUNC(handle, "plugin_stop", stop_fn);

    if (!init_fn || !destroy_fn) {
        SVC_LOG_ERROR("P2.2: PluginD: Missing required symbols (init/destroy) for %s",
                      metadata->name);
        airy_dl_close(handle);
        return AIRY_ERR_NOT_FOUND;
    }

    plugin_node_t *node = (plugin_node_t *)AIRY_CALLOC(1, sizeof(plugin_node_t));
    if (!node) {
        airy_dl_close(handle);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    AIRY_MEMCPY(&node->desc.metadata, metadata, sizeof(plugin_metadata_t));
    node->desc.init = init_fn;
    node->desc.destroy = destroy_fn;
    node->desc.start = start_fn;
    node->desc.stop = stop_fn;
    node->desc.handle = handle;
    node->desc.user_data = NULL;
    node->desc.state = PLUGIN_STATE_LOADED;
    atomic_init(&node->refs, 0);
    atomic_init(&node->unloaded, false);
    atomic_init(&node->torn, false);

    AIRY_STRNCPY_TERM(node->desc.library_path, library_path, sizeof(node->desc.library_path));
    if (config_path) {
        AIRY_STRNCPY_TERM(node->desc.config_path, config_path, sizeof(node->desc.config_path));
    }

    node->load_time_ns = airy_time_ns();
    void *user_data = NULL;
    int init_ret = init_fn(config_path, &user_data);
    if (init_ret != 0) {
        SVC_LOG_ERROR("P2.2: PluginD: Plugin init failed: %s (err=%d)", metadata->name, init_ret);
        node->desc.state = PLUGIN_STATE_ERROR;
        node->stats.error_count++;

    } else {
        node->desc.user_data = user_data;
        node->desc.state = PLUGIN_STATE_INITIALIZED;
    }

    node->stats.load_count++;

    sync_rwlock_write_lock_ex(g_plugin_registry.rwlock, NULL);
    node->next = g_plugin_registry.head;
    g_plugin_registry.head = node;
    g_plugin_registry.count++;
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);

    if (out_name) {
        *out_name = metadata->name;
    }

    SVC_LOG_INFO("P2.2: PluginD: Plugin loaded: %s v%s (type=%d, state=%d)", metadata->name,
                 metadata->version, metadata->type, node->desc.state);

    return 0;
}

int plugin_service_unload(const char *name)
{
    dm_metric_add("airy_plugin_lifecycle_total", 1.0, "count");
    if (!name)
        return AIRY_ERR_INVALID_PARAM;

    sync_rwlock_write_lock_ex(g_plugin_registry.rwlock, NULL);

    plugin_node_t **prev = &g_plugin_registry.head;
    while (*prev) {
        plugin_node_t *node = *prev;
        if (strcmp(node->desc.metadata.name, name) == 0) {
            *prev = node->next;
            g_plugin_registry.count--;
            atomic_store(&node->unloaded, true);
            sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
            plg_reap(node);
            SVC_LOG_INFO("P2.2: PluginD: Plugin unloaded: %s", name);
            return 0;
        }
        prev = &(*prev)->next;
    }

    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
    return AIRY_ERR_NOT_FOUND;
}

int plugin_service_start(const char *name)
{
    dm_metric_add("airy_plugin_lifecycle_total", 1.0, "count");
    if (!name)
        return AIRY_ERR_INVALID_PARAM;

    /* Look up under the lock + snapshot the callback (user callbacks may be
     * slow/blocking during plugin init; moved out of the write lock to avoid
     * blocking all registry reads) */
    int (*start_fn)(void *) = NULL;
    void *user_data = NULL;

    sync_rwlock_write_lock_ex(g_plugin_registry.rwlock, NULL);
    plugin_node_t *node = plg_node_find(name);
    if (!node) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return AIRY_ERR_NOT_FOUND;
    }

    if (node->desc.state == PLUGIN_STATE_RUNNING) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return 0;
    }

    if (node->desc.state == PLUGIN_STATE_ERROR) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return AIRY_ERR_STATE_ERROR;
    }

    if (node->desc.start) {
        start_fn = node->desc.start;
        user_data = node->desc.user_data;
    }
    node->desc.state = PLUGIN_STATE_STARTING;
    plg_hold(node);
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);

    int ret = 0;
    if (start_fn) {
        ret = start_fn(user_data);
    }

    sync_rwlock_write_lock_ex(g_plugin_registry.rwlock, NULL);
    const bool gone = atomic_load(&node->unloaded);
    if (!gone) {
        if (ret != 0) {
            node->desc.state = PLUGIN_STATE_ERROR;
            node->stats.error_count++;
        } else {
            node->desc.state = PLUGIN_STATE_RUNNING;
        }
    }
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
    plg_drop(node);

    if (gone)
        return AIRY_ERR_NOT_FOUND;
    if (ret != 0) {
        SVC_LOG_ERROR("P2.2: PluginD: Plugin start failed: %s (err=%d)", name, ret);
        return AIRY_ERR_EXEC_FAIL;
    }
    SVC_LOG_INFO("P2.2: PluginD: Plugin started: %s", name);
    return 0;
}

int plugin_service_stop(const char *name)
{
    dm_metric_add("airy_plugin_lifecycle_total", 1.0, "count");
    if (!name)
        return AIRY_ERR_INVALID_PARAM;

    sync_rwlock_write_lock_ex(g_plugin_registry.rwlock, NULL);
    plugin_node_t *node = plg_node_find(name);
    if (!node) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return AIRY_ERR_NOT_FOUND;
    }

    if (node->desc.state != PLUGIN_STATE_RUNNING) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return 0;
    }

    if (node->desc.stop) {
        node->desc.stop(node->desc.user_data);
    }

    node->desc.state = PLUGIN_STATE_INITIALIZED;

    node->stats.uptime_ns += airy_time_ns() - node->load_time_ns;

    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);

    SVC_LOG_INFO("P2.2: PluginD: Plugin stopped: %s", name);
    return 0;
}

int plugin_service_execute(const char *name, const char *json_input, char **json_output)
{
    if (!name || !json_input || !json_output)
        return AIRY_ERR_INVALID_PARAM;
    *json_output = NULL;

    /* Snapshot the exec function and user_data under the lock (same pattern
     * as plugin_service_start, avoiding the dlclose race; user callbacks run
     * outside the lock) */
    int (*exec_fn)(const char *, char **) = NULL;
    sync_rwlock_read_lock_ex(g_plugin_registry.rwlock, NULL);
    plugin_node_t *node = plg_node_find(name);
    if (!node) {
        sync_rwlock_unlock_ex(g_plugin_registry.rwlock);
        return AIRY_ERR_NOT_FOUND;
    }
    void *sym = airy_dl_sym(node->desc.handle, "plugin_execute");
    if (sym) {
        AIRY_MEMCPY(&exec_fn, &sym, sizeof(sym));
    }
    plg_hold(node);
    sync_rwlock_unlock_ex(g_plugin_registry.rwlock);

    if (!exec_fn) {
        plg_drop(node);
        SVC_LOG_WARN("P2.2: PluginD: plugin '%s' does not export plugin_execute", name);
        return AIRY_ERR_NOT_FOUND;
    }

    int ret = exec_fn(json_input, json_output);
    plg_drop(node);
    if (ret != 0) {
        SVC_LOG_ERROR("P2.2: PluginD: plugin_execute failed: %s (err=%d)", name, ret);
        return AIRY_ERR_EXEC_FAIL;
    }
    if (!*json_output) {
        SVC_LOG_ERROR("P2.2: PluginD: plugin_execute returned empty output: %s", name);
        return AIRY_ERR_EXEC_FAIL;
    }
    return 0;
}
