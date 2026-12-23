// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_prov_del.c
 * @brief Desktop provider 删除：引用校验、tombstone 与热重载（0.1.21 g7）。
 *
 * 删除前合并托管层与注册表的模型清单，默认模型与角色槽位仍被引用的
 * 条目拒绝删除；通过后写 tombstone、清理 secrets.env 并热重载，重载被拒
 * 时回滚托管文件。
 */

#include "rpc/service_prov_int.h"

#include "airy_memory.h"
#include "error.h"
#include "platform_paths.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *target;
    const char *models[PROV_MAX_MODELS];
    size_t n;
    int found;
} reg_collect_t;

static int reg_collect_cb(const provider_t *prov, void *ud)
{
    reg_collect_t *c = (reg_collect_t *)ud;
    if (!prov || !c || !prov->name)
        return 0;
    if (strcmp(prov->name, c->target) != 0)
        return 0;
    c->found = 1;
    if (prov->models) {
        for (size_t i = 0; prov->models[i] && c->n < PROV_MAX_MODELS; ++i)
            c->models[c->n++] = prov->models[i];
    }
    return 0;
}

static int collect_models(const char *target, cJSON *ent, reg_collect_t *out)
{
    AIRY_MEMSET(out, 0, sizeof(*out));
    out->target = target;
    if (ent && cJSON_IsObject(ent)) {
        cJSON *ms = cJSON_GetObjectItem(ent, "models");
        int mc = (ms && cJSON_IsArray(ms)) ? cJSON_GetArraySize(ms) : 0;
        for (int j = 0; j < mc && out->n < PROV_MAX_MODELS; ++j) {
            cJSON *mv = cJSON_GetArrayItem(ms, j);
            if (cJSON_IsString(mv) && mv->valuestring && mv->valuestring[0])
                out->models[out->n++] = mv->valuestring;
        }
    }
    return 0;
}

static int model_in_list(const reg_collect_t *c, const char *m)
{
    for (size_t i = 0; i < c->n; ++i)
        if (c->models[i] && strcmp(c->models[i], m) == 0)
            return 1;
    return 0;
}

static int check_refs(const llm_service_t *svc, const reg_collect_t *c, char *err, size_t cap)
{
    for (size_t i = 0; i < c->n; ++i) {
        const char *m = c->models[i];
        if (!m || !m[0])
            continue;
        int rc = svc_model_ref(svc, m, err, cap);
        if (rc != 0)
            return rc;
    }
    return 0;
}

static int delete_validate(const char *provider_id, char *err, size_t cap)
{
    if (!provider_id || !provider_id[0] || strlen(provider_id) > 128) {
        if (err && cap)
            snprintf(err, cap, "provider_id is required");
        return AIRY_ERR_INVALID_PARAM;
    }
    for (const char *p = provider_id; *p; ++p) {
        if ((unsigned char)*p < 0x20) {
            if (err && cap)
                snprintf(err, cap, "invalid provider_id");
            return AIRY_ERR_INVALID_PARAM;
        }
    }
    return 0;
}

static void tgt_from_store(cJSON *providers, const char *provider_id, const char *model_want,
                           char *target, size_t cap)
{
    int idx = -1;
    const char *mid = NULL;
    if (pv_find_entry(providers, provider_id, NULL, &mid, &idx) && mid)
        AIRY_STRNCPY_TERM(target, mid, cap);
    if (!target[0]) {
        mid = NULL;
        idx = -1;
        if (pv_find_entry(providers, NULL, model_want, &mid, &idx) && mid)
            AIRY_STRNCPY_TERM(target, mid, cap);
    }
}

static void tgt_from_reg(const llm_service_t *svc, const char *provider_id, const char *model_want,
                         char *target, size_t cap)
{
    provider_registry_t *reg = svc_registry(svc);
    if (!reg)
        return;
    reg_collect_t tmp;
    AIRY_MEMSET(&tmp, 0, sizeof(tmp));
    tmp.target = provider_id;
    provider_reg_walk(reg, reg_collect_cb, &tmp);
    if (tmp.found) {
        AIRY_STRNCPY_TERM(target, provider_id, cap);
        return;
    }
    const provider_t *owner = provider_registry_find(reg, model_want);
    if (owner && owner->name)
        AIRY_STRNCPY_TERM(target, owner->name, cap);
}

static void resolve_target(const llm_service_t *svc, cJSON *providers, const char *provider_id,
                           const char *model_want, char *target, size_t cap)
{
    tgt_from_store(providers, provider_id, model_want, target, cap);
    if (!target[0])
        tgt_from_reg(svc, provider_id, model_want, target, cap);
}

static void collect_refs(const llm_service_t *svc, cJSON *providers, const char *target,
                         reg_collect_t *refs)
{
    const char *mid = NULL;
    int idx = -1;
    cJSON *ent = pv_find_entry(providers, target, NULL, &mid, &idx) && idx >= 0
                     ? cJSON_GetArrayItem(providers, idx)
                     : NULL;
    collect_models(target, ent, refs);
    provider_registry_t *reg = svc_registry(svc);
    if (!reg)
        return;
    reg_collect_t rr;
    AIRY_MEMSET(&rr, 0, sizeof(rr));
    rr.target = target;
    provider_reg_walk(reg, reg_collect_cb, &rr);
    for (size_t i = 0; i < rr.n && refs->n < PROV_MAX_MODELS; ++i) {
        if (!model_in_list(refs, rr.models[i]))
            refs->models[refs->n++] = rr.models[i];
    }
    if (rr.found)
        refs->found = 1;
}

static void drop_entries(cJSON *providers, const char *target, char *old_env_buf, size_t cap,
                         int *had_env)
{
    for (int i = cJSON_GetArraySize(providers) - 1; i >= 0; --i) {
        cJSON *it = cJSON_GetArrayItem(providers, i);
        if (!it || !cJSON_IsObject(it))
            continue;
        const char *eid = pv_jstr(it, "id");
        if (!eid || !eid[0])
            eid = pv_jstr(it, "name");
        if (!eid || strcmp(eid, target) != 0)
            continue;
        const char *env = pv_jstr(it, "api_key_env");
        if (env && env[0]) {
            AIRY_STRNCPY_TERM(old_env_buf, env, cap);
            *had_env = 1;
        }
        cJSON *d = cJSON_DetachItemFromArray(providers, i);
        cJSON_Delete(d);
    }
}

static void del_emit(const char *target, char **out_json)
{
    if (!out_json)
        return;
    cJSON *res = cJSON_CreateObject();
    if (!res)
        return;
    cJSON_AddBoolToObject(res, "deleted", 1);
    cJSON_AddStringToObject(res, "provider_id", target);
    *out_json = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
}

static int del_commit(llm_service_t *svc, const char *path, const char *dir, cJSON *doc,
                      char *old_raw, size_t old_len, const char *old_env_buf, int had_env,
                      char *err, size_t cap)
{
    int rc = pv_store_write(path, doc);
    cJSON_Delete(doc);
    if (rc != 0) {
        if (err && cap)
            snprintf(err, cap, "failed to write provider store");
        AIRY_FREE(old_raw);
        return rc;
    }
    rc = pv_reload_rb(svc, path, old_raw, old_len, err, cap);
    AIRY_FREE(old_raw);
    if (rc != 0)
        return rc;
    if (had_env && old_env_buf[0])
        (void)pv_secret_put(dir, old_env_buf, NULL);
    return 0;
}

static int del_target(llm_service_t *svc, cJSON *providers, const char *provider_id, char *target,
                      size_t tcap, char *err, size_t cap)
{
    const char *model_want = provider_id;
    if (strncmp(provider_id, "model-", 6) == 0 && provider_id[6])
        model_want = provider_id + 6;
    resolve_target(svc, providers, provider_id, model_want, target, tcap);
    if (!target[0]) {
        if (err && cap)
            snprintf(err, cap, "provider '%s' not found", provider_id);
        return AIRY_ERR_INVALID_PARAM;
    }
    return 0;
}

static int delete_perform(llm_service_t *svc, cJSON *doc, const char *provider_id, const char *path,
                          const char *dir, char *old_raw, size_t old_len, char **out_json,
                          char *err, size_t cap)
{
    cJSON *providers = pv_doc_arr(doc, "providers");
    cJSON *deleted = pv_doc_arr(doc, "deleted");
    if (!providers || !deleted) {
        cJSON_Delete(doc);
        AIRY_FREE(old_raw);
        if (err && cap)
            snprintf(err, cap, "out of memory");
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    char target[PROV_ID_MAX + 1] = {0};
    int rc = del_target(svc, providers, provider_id, target, sizeof(target), err, cap);
    if (rc != 0) {
        cJSON_Delete(doc);
        AIRY_FREE(old_raw);
        return rc;
    }
    reg_collect_t refs;
    collect_refs(svc, providers, target, &refs);
    rc = check_refs(svc, &refs, err, cap);
    if (rc != 0) {
        cJSON_Delete(doc);
        AIRY_FREE(old_raw);
        return rc;
    }
    char old_env_buf[PROV_ENV_MAX + 1] = {0};
    int had_env = 0;
    drop_entries(providers, target, old_env_buf, sizeof(old_env_buf), &had_env);
    if (!pv_tombstone(deleted, target))
        cJSON_AddItemToArray(deleted, cJSON_CreateString(target));
    rc = del_commit(svc, path, dir, doc, old_raw, old_len, old_env_buf, had_env, err, cap);
    if (rc != 0)
        return rc;
    del_emit(target, out_json);
    return 0;
}

static int del_path(const char **dir, char *path, size_t pcap, char *err, size_t cap)
{
    *dir = airy_config_dir();
    if (!*dir || !(*dir)[0] || prov_store_path(path, pcap) != 0) {
        if (err && cap)
            snprintf(err, cap, "config directory unavailable");
        return AIRY_ERR_STATE_ERROR;
    }
    return 0;
}

int prov_store_del(llm_service_t *svc, const char *provider_id, char **out_json, char *err,
                   size_t cap)
{
    if (out_json)
        *out_json = NULL;
    if (err && cap)
        err[0] = '\0';
    if (!svc) {
        if (err && cap)
            snprintf(err, cap, "provider_id is required");
        return AIRY_ERR_INVALID_PARAM;
    }
    int rc = delete_validate(provider_id, err, cap);
    if (rc != 0)
        return rc;
    const char *dir = NULL;
    char path[1024];
    rc = del_path(&dir, path, sizeof(path), err, cap);
    if (rc != 0)
        return rc;
    char *old_raw = NULL;
    int existed = 0;
    cJSON *doc = NULL;
    rc = pv_store_load(path, 1, &doc, &old_raw, &existed, err, cap);
    if (rc != 0 || !doc)
        return rc != 0 ? rc : AIRY_ERR_STATE_ERROR;
    size_t old_len = old_raw ? strlen(old_raw) : 0;
    return delete_perform(svc, doc, provider_id, path, dir, old_raw, old_len, out_json, err, cap);
}
