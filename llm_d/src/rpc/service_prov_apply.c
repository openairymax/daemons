// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_prov_apply.c
 * @brief Desktop provider 托管层叠加：tombstone 过滤 + 同名覆盖（0.1.21 g7）。
 *
 * 托管 JSON 条目 → provider_config_t 后叠加到主配置/用户 model.yaml 的
 * 合并结果上；本文件不写盘，启动与热重载共用同一条叠加链路。
 */

#include "rpc/service_prov_int.h"

#include "airy_memory.h"
#include "error.h"
#include "svc_logger.h"

#include <string.h>

static void attach_env(provider_config_t *out, const char *env)
{
    if (!env || !env[0])
        return;
    size_t el = strlen(env);
    char *k = (char *)AIRY_MALLOC(el + 5);
    if (!k)
        return;
    AIRY_MEMCPY(k, "env:", 4);
    AIRY_MEMCPY(k + 4, env, el + 1);
    out->api_key = k;
}

static void attach_models(provider_config_t *out, cJSON *it)
{
    cJSON *models = cJSON_GetObjectItem(it, "models");
    if (!models || !cJSON_IsArray(models))
        return;
    int n = cJSON_GetArraySize(models);
    if (n > PROV_MAX_MODELS)
        n = PROV_MAX_MODELS;
    out->models = (char **)AIRY_CALLOC((size_t)n + 1, sizeof(char *));
    if (!out->models)
        return;
    size_t m = 0;
    for (int i = 0; i < n; ++i) {
        cJSON *mv = cJSON_GetArrayItem(models, i);
        if (cJSON_IsString(mv) && mv->valuestring && mv->valuestring[0])
            out->models[m++] = AIRY_STRDUP(mv->valuestring);
    }
    out->models[m] = NULL;
}

/* 托管 JSON 条目 → provider_config_t；结构非法返回 -1（启动叠加时跳过）。 */
static int entry_to_prov(const cJSON *it, provider_config_t *out)
{
    if (!it || !out)
        return -1;
    AIRY_MEMSET(out, 0, sizeof(*out));
    const char *name = pv_jstr(it, "id");
    if (!name || !name[0])
        name = pv_jstr(it, "name");
    if (!pv_id_ok(name))
        return -1;
    const char *base = pv_jstr(it, "base_url");
    const char *fmt = pv_jstr(it, "api_format");
    out->name = AIRY_STRDUP(name);
    out->api_base = AIRY_STRDUP(base ? base : "");
    out->api_format = AIRY_STRDUP(fmt && fmt[0] ? fmt : "chat");
    attach_env(out, pv_jstr(it, "api_key_env"));
    attach_models(out, (cJSON *)it);
    if (!out->name || !out->api_base || !out->api_format) {
        prov_cfg_clear(out);
        return -1;
    }
    return 0;
}

static void filter_tomb(provider_config_t *provs, size_t *n, cJSON *del)
{
    if (!provs || *n == 0 || !del || !cJSON_IsArray(del))
        return;
    size_t keep = 0;
    for (size_t i = 0; i < *n; ++i) {
        if (provs[i].name && pv_tombstone(del, provs[i].name)) {
            prov_cfg_clear(&provs[i]);
            continue;
        }
        if (keep != i) {
            provs[keep] = provs[i];
            AIRY_MEMSET(&provs[i], 0, sizeof(provs[i]));
        }
        ++keep;
    }
    *n = keep;
}

static provider_config_t *build_managed(cJSON *doc, size_t *out_n)
{
    *out_n = 0;
    cJSON *arr = cJSON_GetObjectItem(doc, "providers");
    if (!arr || !cJSON_IsArray(arr))
        return NULL;
    int n = cJSON_GetArraySize(arr);
    if (n <= 0)
        return NULL;
    provider_config_t *managed = (provider_config_t *)AIRY_CALLOC((size_t)n, sizeof(provider_config_t));
    if (!managed)
        return NULL;
    size_t mn = 0;
    for (int i = 0; i < n; ++i) {
        if (entry_to_prov(cJSON_GetArrayItem(arr, i), &managed[mn]) == 0)
            ++mn;
    }
    *out_n = mn;
    return managed;
}

static void merge_managed(provider_config_t **provs, size_t *prov_n, provider_config_t *managed,
                          size_t mn)
{
    if (mn == 0)
        return;
    provider_config_t *merged = NULL;
    size_t outn = 0;
    merge_provider_configs(*provs, *prov_n, managed, mn, &merged, &outn);
    if (merged) {
        free_provider_configs(*provs, *prov_n);
        *provs = merged;
        *prov_n = outn;
    } else {
        SVC_LOG_WARN("C-L02: SVC: PROV-STORE-MERGE out of memory");
    }
}

int prov_apply(provider_config_t **provs, size_t *prov_n)
{
    if (!provs || !prov_n)
        return AIRY_ERR_INVALID_PARAM;
    char path[1024];
    if (prov_store_path(path, sizeof(path)) != 0)
        return 0;
    cJSON *doc = NULL;
    int rc = pv_store_load(path, 0, &doc, NULL, NULL, NULL, 0);
    if (rc != 0 || !doc)
        return rc;
    filter_tomb(*provs, prov_n, cJSON_GetObjectItem(doc, "deleted"));
    size_t mn = 0;
    provider_config_t *managed = build_managed(doc, &mn);
    merge_managed(provs, prov_n, managed, mn);
    free_provider_configs(managed, mn);
    cJSON_Delete(doc);
    return 0;
}
