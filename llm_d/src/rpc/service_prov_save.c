// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_prov_save.c
 * @brief Desktop provider 保存/更新：校验、密钥落盘、热重载（0.1.21 g7）。
 *
 * 线格式由调用方显式给出 apiFormat（chat|messages|local），缺省 chat；
 * 机制核不再按厂商名猜测协议（策略与机制分离）。落盘顺序为 secrets.env
 * → llm_providers.json → llm_service_reload，重载被拒时回滚文件。
 */

#include "rpc/service_prov_int.h"

#include "airy_memory.h"
#include "error.h"
#include "platform_paths.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *id;
    const char *display;
    const char *type;
    char base_url[PROV_URL_MAX + 1];
    const char *api_key;
    const char *fmt;
    const char *models[PROV_MAX_MODELS];
    size_t mn;
    int local;
} save_req_t;

typedef struct {
    save_req_t req;
    const char *dir;
    char path[1024];
    char *old_raw;
    size_t old_len;
    cJSON *doc;
    int idx;
    char old_env_buf[PROV_ENV_MAX + 1];
    const char *old_env;
    char env_buf[PROV_ENV_MAX + 1];
    const char *env_key;
    const char *key_to_write;
} save_ctx_t;

static const char *map_api_format(const char *explicit_fmt)
{
    if (!explicit_fmt || !explicit_fmt[0])
        return "chat";
    if (strcmp(explicit_fmt, "chat") != 0 && strcmp(explicit_fmt, "messages") != 0 &&
        strcmp(explicit_fmt, "local") != 0)
        return NULL;
    return explicit_fmt;
}

static void env_name_for(const char *id, char *out, size_t cap)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)id; *p; ++p)
        h = (h ^ *p) * 16777619u;
    char san[41];
    size_t n = 0;
    for (const char *p = id; *p && n < sizeof(san) - 1; ++p) {
        unsigned char c = (unsigned char)*p;
        san[n++] = (char)(isalnum(c) ? toupper(c) : '_');
    }
    san[n] = '\0';
    snprintf(out, cap, "AIRY_DESKTOP_%s_%08X_API_KEY", san, h & 0xffffffffu);
}

static int parse_identity(const cJSON *config, save_req_t *r, char *err, size_t cap)
{
    const char *id = pv_jstr(config, "id");
    if (!id || !id[0])
        id = pv_jstr(config, "name");
    if (!pv_id_ok(id)) {
        if (err && cap)
            snprintf(err, cap, "provider id missing or invalid (allowed [A-Za-z0-9._-], max %d)",
                     PROV_ID_MAX);
        return AIRY_ERR_INVALID_PARAM;
    }
    r->id = id;
    const char *display = pv_jstr(config, "name");
    r->display = (display && display[0]) ? display : id;
    const char *type = pv_jstr(config, "type");
    r->type = (type && type[0]) ? type : "custom";
    if (strlen(r->type) > 63) {
        if (err && cap)
            snprintf(err, cap, "provider type too long");
        return AIRY_ERR_INVALID_PARAM;
    }
    return 0;
}

static int parse_conn(const cJSON *config, save_req_t *r, char *err, size_t cap)
{
    const char *raw_url = pv_jstr_alt(config, "baseUrl", "base_url");
    if (pv_url_norm(raw_url, r->base_url, sizeof(r->base_url)) != 0) {
        if (err && cap)
            snprintf(err, cap, "baseUrl must be an http(s) URL without spaces");
        return AIRY_ERR_INVALID_PARAM;
    }
    const char *api_key = pv_jstr_alt(config, "apiKey", "api_key");
    r->api_key = api_key;
    if (api_key && api_key[0] && !pv_key_ok(api_key)) {
        if (err && cap)
            snprintf(err, cap, "invalid apiKey");
        return AIRY_ERR_INVALID_PARAM;
    }
    const char *explicit_fmt = pv_jstr_alt(config, "apiFormat", "api_format");
    r->fmt = map_api_format(explicit_fmt);
    if (!r->fmt) {
        if (err && cap)
            snprintf(err, cap, "unsupported api_format (want chat|messages|local)");
        return AIRY_ERR_INVALID_PARAM;
    }
    r->local = (strcmp(r->fmt, "local") == 0);
    return 0;
}

static void model_add_uniq(save_req_t *r, const char *m)
{
    if (!m || r->mn >= PROV_MAX_MODELS)
        return;
    for (size_t k = 0; k < r->mn; ++k) {
        if (strcmp(r->models[k], m) == 0)
            return;
    }
    r->models[r->mn++] = m;
}

static void cfg_add_models(const cJSON *config, save_req_t *r)
{
    const char *m0 = pv_jstr(config, "model");
    if (m0 && m0[0])
        model_add_uniq(r, m0);
    cJSON *marr = cJSON_GetObjectItem((cJSON *)config, "models");
    if (!marr || !cJSON_IsArray(marr))
        return;
    int mc = cJSON_GetArraySize(marr);
    for (int i = 0; i < mc && r->mn < PROV_MAX_MODELS; ++i) {
        cJSON *mv = cJSON_GetArrayItem(marr, i);
        if (cJSON_IsString(mv) && mv->valuestring)
            model_add_uniq(r, mv->valuestring);
    }
}

static int validate_models(save_req_t *r, char *err, size_t cap)
{
    if (r->mn == 0) {
        if (err && cap)
            snprintf(err, cap, "model is required");
        return AIRY_ERR_INVALID_PARAM;
    }
    for (size_t i = 0; i < r->mn; ++i) {
        if (!pv_model_ok(r->models[i])) {
            if (err && cap)
                snprintf(err, cap, "invalid model id '%s'", r->models[i] ? r->models[i] : "");
            return AIRY_ERR_INVALID_PARAM;
        }
    }
    return 0;
}

static int parse_save_req(const cJSON *config, save_req_t *r, char *err, size_t cap)
{
    AIRY_MEMSET(r, 0, sizeof(*r));
    int rc = parse_identity(config, r, err, cap);
    if (rc != 0)
        return rc;
    rc = parse_conn(config, r, err, cap);
    if (rc != 0)
        return rc;
    cfg_add_models(config, r);
    return validate_models(r, err, cap);
}

static int resolve_env(const save_req_t *r, const char *old_env, char *env_buf, size_t cap,
                       const char **env_key, const char **key_to_write, char *err, size_t ecap)
{
    *env_key = NULL;
    *key_to_write = NULL;
    if (r->local)
        return 0;
    if (r->api_key && r->api_key[0]) {
        env_name_for(r->id, env_buf, cap);
        *env_key = env_buf;
        *key_to_write = r->api_key;
        return 0;
    }
    if (old_env && old_env[0]) {
        *env_key = old_env;
        return 0;
    }
    if (err && ecap)
        snprintf(err, ecap, "apiKey is required for api_format '%s'", r->fmt);
    return AIRY_ERR_INVALID_PARAM;
}

static int models_taken(const llm_service_t *svc, const save_req_t *r, char *err, size_t cap)
{
    provider_registry_t *reg = svc_registry(svc);
    if (!reg)
        return 0;
    for (size_t i = 0; i < r->mn; ++i) {
        const provider_t *owner = provider_registry_find(reg, r->models[i]);
        if (owner && owner->name && strcmp(owner->name, r->id) != 0) {
            if (err && cap)
                snprintf(err, cap, "model '%s' is already served by provider '%s'", r->models[i],
                         owner->name);
            return AIRY_ERR_INVALID_PARAM;
        }
    }
    return 0;
}

static void save_ctx_free(save_ctx_t *c)
{
    if (c->doc) {
        cJSON_Delete(c->doc);
        c->doc = NULL;
    }
    if (c->old_raw) {
        AIRY_FREE(c->old_raw);
        c->old_raw = NULL;
    }
}

static void save_old_env(save_ctx_t *c, cJSON *providers)
{
    c->old_env = NULL;
    if (c->idx < 0)
        return;
    const char *env = pv_jstr(cJSON_GetArrayItem(providers, c->idx), "api_key_env");
    if (env && env[0]) {
        AIRY_STRNCPY_TERM(c->old_env_buf, env, sizeof(c->old_env_buf));
        c->old_env = c->old_env_buf;
    }
}

static int save_open_store(save_ctx_t *c, char *err, size_t cap)
{
    c->dir = airy_config_dir();
    if (!c->dir || !c->dir[0]) {
        if (err && cap)
            snprintf(err, cap, "config directory unavailable");
        return AIRY_ERR_STATE_ERROR;
    }
    if (prov_store_path(c->path, sizeof(c->path)) != 0) {
        if (err && cap)
            snprintf(err, cap, "provider store path unavailable");
        return AIRY_ERR_STATE_ERROR;
    }
    int existed = 0;
    int rc = pv_store_load(c->path, 1, &c->doc, &c->old_raw, &existed, err, cap);
    if (rc != 0 || !c->doc)
        return rc != 0 ? rc : AIRY_ERR_STATE_ERROR;
    c->old_len = c->old_raw ? strlen(c->old_raw) : 0;
    return 0;
}

static int save_prepare(const cJSON *config, save_ctx_t *c, char *err, size_t cap)
{
    AIRY_MEMSET(c, 0, sizeof(*c));
    c->idx = -1;
    int rc = parse_save_req(config, &c->req, err, cap);
    if (rc != 0)
        return rc;
    rc = save_open_store(c, err, cap);
    if (rc != 0)
        return rc;
    cJSON *providers = pv_doc_arr(c->doc, "providers");
    cJSON *deleted = pv_doc_arr(c->doc, "deleted");
    if (!providers || !deleted) {
        save_ctx_free(c);
        if (err && cap)
            snprintf(err, cap, "out of memory");
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    (void)deleted;
    const char *found_id = NULL;
    pv_find_entry(providers, c->req.id, NULL, &found_id, &c->idx);
    save_old_env(c, providers);
    return 0;
}

static int save_secret(llm_service_t *svc, save_ctx_t *c, char *err, size_t cap)
{
    int rc = resolve_env(&c->req, c->old_env, c->env_buf, sizeof(c->env_buf), &c->env_key,
                         &c->key_to_write, err, cap);
    if (rc != 0)
        return rc;
    rc = models_taken(svc, &c->req, err, cap);
    if (rc != 0)
        return rc;
    if (!c->req.local && c->key_to_write) {
        if (pv_secret_put(c->dir, c->env_key, c->key_to_write) != 0) {
            if (err && cap)
                snprintf(err, cap, "failed to write secrets.env");
            return AIRY_ERR_IO;
        }
    }
    return 0;
}

static int save_entry(cJSON *providers, cJSON *deleted, const save_req_t *r, int idx,
                      const char *env_key)
{
    cJSON *entry = cJSON_CreateObject();
    if (!entry)
        return AIRY_ERR_OUT_OF_MEMORY;
    cJSON_AddStringToObject(entry, "id", r->id);
    cJSON_AddStringToObject(entry, "type", r->type);
    cJSON_AddStringToObject(entry, "base_url", r->base_url);
    cJSON_AddStringToObject(entry, "api_format", r->fmt);
    if (env_key)
        cJSON_AddStringToObject(entry, "api_key_env", env_key);
    cJSON *ms = cJSON_AddArrayToObject(entry, "models");
    for (size_t i = 0; i < r->mn; ++i)
        cJSON_AddItemToArray(ms, cJSON_CreateString(r->models[i]));
    cJSON_AddBoolToObject(entry, "configured", 1);
    if (idx >= 0)
        cJSON_ReplaceItemInArray(providers, idx, entry);
    else
        cJSON_AddItemToArray(providers, entry);
    pv_arr_del(deleted, r->id);
    return 0;
}

static int save_commit(llm_service_t *svc, save_ctx_t *c, char *err, size_t cap)
{
    cJSON *providers = cJSON_GetObjectItem(c->doc, "providers");
    cJSON *deleted = cJSON_GetObjectItem(c->doc, "deleted");
    int rc = save_entry(providers, deleted, &c->req, c->idx, c->env_key);
    if (rc != 0) {
        save_ctx_free(c);
        return rc;
    }
    rc = pv_store_write(c->path, c->doc);
    cJSON_Delete(c->doc);
    c->doc = NULL;
    if (rc != 0) {
        if (err && cap)
            snprintf(err, cap, "failed to write provider store");
        AIRY_FREE(c->old_raw);
        c->old_raw = NULL;
        return rc;
    }
    if (c->req.local && c->old_env) {
        char old_env_copy[PROV_ENV_MAX + 1];
        AIRY_STRNCPY_TERM(old_env_copy, c->old_env, sizeof(old_env_copy));
        (void)pv_secret_put(c->dir, old_env_copy, NULL);
    }
    rc = pv_reload_rb(svc, c->path, c->old_raw, c->old_len, err, cap);
    AIRY_FREE(c->old_raw);
    c->old_raw = NULL;
    return rc;
}

static void save_emit(const save_ctx_t *c, char **out_json)
{
    if (!out_json)
        return;
    cJSON *res = cJSON_CreateObject();
    if (!res)
        return;
    cJSON_AddBoolToObject(res, "saved", 1);
    cJSON_AddStringToObject(res, "id", c->req.id);
    cJSON_AddStringToObject(res, "name", c->req.display);
    cJSON_AddStringToObject(res, "type", c->req.type);
    cJSON_AddStringToObject(res, "model", c->req.models[0]);
    cJSON_AddStringToObject(res, "base_url", c->req.base_url);
    cJSON_AddStringToObject(res, "api_format", c->req.fmt);
    cJSON_AddBoolToObject(res, "configured", 1);
    *out_json = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
}

int prov_store_save(llm_service_t *svc, const cJSON *config, char **out_json, char *err,
                    size_t cap)
{
    if (out_json)
        *out_json = NULL;
    if (err && cap)
        err[0] = '\0';
    if (!svc || !config || !cJSON_IsObject(config)) {
        if (err && cap)
            snprintf(err, cap, "invalid provider config");
        return AIRY_ERR_INVALID_PARAM;
    }
    save_ctx_t c;
    int rc = save_prepare(config, &c, err, cap);
    if (rc != 0)
        return rc;
    rc = save_secret(svc, &c, err, cap);
    if (rc != 0) {
        save_ctx_free(&c);
        return rc;
    }
    rc = save_commit(svc, &c, err, cap);
    if (rc != 0)
        return rc;
    save_emit(&c, out_json);
    return 0;
}
