/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file plugin_service.h
 * @brief Plugin daemon service interface.
 *
 * The Plugin daemon manages dynamic-plugin loading, unloading, lifecycle
 * and sandboxing. Supported plugin types:
 *   - TOOL_PROVIDER:     tool-provider plugin
 *   - PROTOCOL_ADAPTER:  protocol-adapter plugin
 *   - MEMORY_PROVIDER:   memory-provider plugin
 *   - HOOK_EXTENSION:    hook-extension plugin
 *
 * @owner team-A
 * @see contracts/contract_A_B.h section 3 (protocol-adapter vtable)
 */

#ifndef AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_SERVICE_H
#define AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_SERVICE_H

#include "plugin_types.h"

AIRY_ABI_BEGIN


/**
 * @brief Load a plugin from a dynamic library.
 * @param library_path Dynamic-library path
 * @param config_path  Config file path
 * @param out_name     Output plugin name
 * @return 0 on success, non-zero on failure
 */
int plugin_service_load(const char *library_path, const char *config_path, const char **out_name);

/**
 * @brief Unload a plugin.
 * @param name Plugin name
 * @return 0 on success, non-zero on failure
 */
int plugin_service_unload(const char *name);

/**
 * @brief Start a plugin.
 * @param name Plugin name
 * @return 0 on success, non-zero on failure
 */
int plugin_service_start(const char *name);

/**
 * @brief Stop a plugin.
 * @param name Plugin name
 * @return 0 on success, non-zero on failure
 */
int plugin_service_stop(const char *name);

/**
 * @brief Get plugin metadata.
 * @param name     Plugin name
 * @param metadata Output metadata
 * @return 0 on success, non-zero on failure
 */
int plugin_service_get_metadata(const char *name, plugin_metadata_t *metadata);

/**
 * @brief Get the plugin state.
 * @param name  Plugin name
 * @return Plugin state
 */
plugin_state_t plugin_service_get_state(const char *name);

/**
 * @brief Get plugin statistics.
 * @param name  Plugin name
 * @param stats Output statistics
 * @return 0 on success, non-zero on failure
 */
int plugin_service_get_stats(const char *name, plugin_stats_t *stats);

/**
 * @brief Get daemon-level aggregate statistics across all loaded plugins.
 * @param out_count  Output loaded-plugin count
 * @param out_loads  Output total load count
 * @param out_errors Output total error count
 * @param out_errors Output summed error_count
 * @return 0 on success
 */
int plugin_service_get_daemon_stats(size_t *out_count, uint64_t *out_loads,
                                    uint64_t *out_errors);

/**
 * @brief List all loaded plugins.
 * @param names       Output name array (caller frees)
 * @param count       Output count
 * @param type_filter Type filter (-1 = all types)
 * @return 0 on success, non-zero on failure
 */
int plugin_service_list(char ***names, size_t *count, int type_filter);

/**
 * @brief Execute a plugin (calls the plugin_execute symbol it exports).
 *
 * Skill-type plugins expose a JSON-input -> JSON-output execution entry
 * via plugin_execute, matching the airy_sys_skill_execute() contract in
 * the design docs. tool_d resolves the optional plugin_execute symbol
 * via dlsym; executing a plugin that does not export it returns
 * AIRY_ERR_NOT_FOUND.
 *
 * @param name        Plugin name
 * @param json_input  Input JSON string
 * @param json_output Output JSON string (allocated by the plugin, caller AIRY_FREEs)
 * @return 0 on success, non-zero on failure
 */
int plugin_service_execute(const char *name, const char *json_input, char **json_output);

AIRY_ABI_END

#endif /* AIRY_RT_DAEMON_PLUGIN_D_PLUGIN_SERVICE_H */
