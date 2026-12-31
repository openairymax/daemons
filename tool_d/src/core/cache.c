// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

#include "airy_memory.h"
/**
 * @file cache.c
 * @brief Tool-result cache key and JSON (de)serialization.
 */

#include "core/cache.h"
#include "error.h"
#include "memory_common.h"

#include <cjson/cJSON.h>

#include <cjson_helpers.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static long long list_mtime(const char *params_json)
{
    cJSON *root = cJSON_Parse(params_json);
    cJSON *p = root ? cJSON_GetObjectItemCaseSensitive(root, "path") : NULL;
    const char *path = (p && cJSON_IsString(p) && p->valuestring[0]) ? p->valuestring : ".";
    struct stat st; long long mt = stat(path, &st) == 0 ? (long long)st.st_mtime : 0;
    cJSON_Delete(root);
    return mt;
}

char *tool_cache_key(const char *tool_id, const char *params_json, const char *agent_id)
{
    if (!tool_id || !params_json) {
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }

    /* Include agent_id in the cache key (SEC: prevents an unauthorized agent
     * from hitting another's approval-cleared cache, bypassing permission
     * approval). Empty agent_id degrades to the anonymous subject; the static
     * ACL is checked before any cache hit. */
    const char *subject = (agent_id && agent_id[0]) ? agent_id : "anonymous";
    int is_list = strcmp(tool_id, "fs_list") == 0;
    long long mt = is_list ? list_mtime(params_json) : 0;

    size_t tool_id_len = strlen(tool_id);
    size_t params_len = strlen(params_json);
    size_t subject_len = strlen(subject);
    size_t len = subject_len + tool_id_len + params_len + 3 + (is_list ? 32 : 0);

    char *key = memory_safe_alloc(len);
    if (!key) {
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }

    snprintf(key, len, mt ? "%s|%s|%s|%lld" : "%s|%s|%s", subject, tool_id, params_json, mt);
    return key;
}

tool_result_t *tool_result_from_json(const char *json)
{

    CJSON_PARSE_GUARD(root, json, { AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed"); });
    tool_result_t *res = AIRY_CALLOC(1, sizeof(tool_result_t));
    if (!res) {

        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }
    cJSON *success = cJSON_GetObjectItem(root, "success");
    cJSON *err_code = cJSON_GetObjectItem(root, "err_code");
    if (cJSON_IsNumber(err_code))
        res->err_code = (airy_err_t)err_code->valueint;
    else if (cJSON_IsNumber(success) && success->valueint == 0)
        /* 旧条目只有 success：失败态必须带非 0 码，否则回填后仍被判成功。 */
        res->err_code = AIRY_ERR_GENERIC_FAIL;
    cJSON *output = cJSON_GetObjectItem(root, "output");
    if (cJSON_IsString(output))
        res->output = memory_safe_strdup(output->valuestring);
    cJSON *error = cJSON_GetObjectItem(root, "error");
    if (cJSON_IsString(error))
        res->error = memory_safe_strdup(error->valuestring);
    cJSON *exit_code = cJSON_GetObjectItem(root, "exit_code");
    if (cJSON_IsNumber(exit_code))
        res->exit_code = exit_code->valueint;

    return res;
}

char *tool_result_to_json(const tool_result_t *res)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "success", tool_result_ok(res) ? 1 : 0);
    cJSON_AddNumberToObject(root, "err_code", (double)res->err_code);
    if (res->output)
        cJSON_AddStringToObject(root, "output", res->output);
    if (res->error)
        cJSON_AddStringToObject(root, "error", res->error);
    cJSON_AddNumberToObject(root, "exit_code", res->exit_code);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}
