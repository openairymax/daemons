// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_prov_store.c
 * @brief Desktop provider 持久化与热重载（0.1.21 g7）。
 *
 * 桌面端实现/删除 LLM provider 原先落在两处 stub；本文件把其收敛到
 * $AIRY_CONFIG_DIR/llm_providers.json 托管层：保存写入条目与
 * secrets.env（0600），删除写 tombstone 抑制主配置/用户 model.yaml
 * 中的同名 provider，两者都在校验后走 llm_service_reload 单一热重载链。
 * 托管层只叠加、不改写用户手写配置，避免与 model.yaml 的 llm: 简化段
 * 互相覆盖。
 */

#include "rpc/prov_store.h"

#include "airy_memory.h"
#include "error.h"
#include "io.h"
#include "platform_paths.h"
#include "rpc/prov_internal.h"
#include "rpc/service.h"
#include "svc_logger.h"

#include "airy_prov/registry.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#define PROV_STORE_FILE "llm_providers.json"
#define PROV_ID_MAX 63
#define PROV_MODEL_MAX 127
#define PROV_URL_MAX 511
#define PROV_KEY_MAX 255
#define PROV_ENV_MAX 127
#define PROV_MAX_MODELS 64

static const char *jstr(const cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItem((cJSON *)obj, key);
    return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}

static const char *jstr_alt(const cJSON *obj, const char *a, const char *b)
{
    const char *v = jstr(obj, a);
    return (v && v[0]) ? v : jstr(obj, b);
}

static int ascii_contains_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!hay || n == 0)
        return 0;
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            ++i;
        if (i == n)
            return 1;
    }
    return 0;
}

static int prov_id_ok(const char *s)
{
    if (!s || !s[0])
        return 0;
    size_t n = strlen(s);
    if (n > PROV_ID_MAX)
        return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static int model_id_ok(const char *s)
{
    if (!s || !s[0])
        return 0;
    size_t n = strlen(s);
    if (n > PROV_MODEL_MAX)
        return 0;
    if (s[0] == ' ' || s[n - 1] == ' ')
        return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f)
            return 0;
    }
    return 1;
}

static int base_url_norm(const char *in, char *out, size_t cap)
{
    if (!in || !in[0])
        return -1;
    size_t n = strlen(in);
    if (n > PROV_URL_MAX || n + 1 > cap)
        return -1;
    if (strncmp(in, "http://", 7) != 0 && strncmp(in, "https://", 8) != 0)
        return -1;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (c <= 0x20 || c == 0x7f)
            return -1;
    }
    while (n > 0 && in[n - 1] == '/')
        --n;
    if (n == 0 || n >= cap)
        return -1;
    AIRY_MEMCPY(out, in, n);
    out[n] = '\0';
    return 0;
}

static int api_key_ok(const char *s)
{
    if (!s || !s[0])
        return 0;
    size_t n = strlen(s);
    if (n > PROV_KEY_MAX)
        return 0;
    if (s[0] == ' ' || s[0] == '\t' || s[n - 1] == ' ' || s[n - 1] == '\t')
        return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f)
            return 0;
    }
    return 1;
}

static const char *map_api_format(const char *type, const char *explicit_fmt)
{
    if (explicit_fmt && explicit_fmt[0]) {
        if (strcmp(explicit_fmt, "chat") != 0 && strcmp(explicit_fmt, "messages") != 0 &&
            strcmp(explicit_fmt, "local") != 0)
            return NULL;
        return explicit_fmt;
    }
    if (ascii_contains_ci(type, "anthropic") || ascii_contains_ci(type, "claude"))
        return "messages";
    if (ascii_contains_ci(type, "ollama") || ascii_contains_ci(type, "local"))
        return "local";
    return "chat";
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

int llm_prov_store_path(char *buf, size_t cap)
{
    const char *dir = airy_config_dir();
    if (!dir || !dir[0] || !buf || cap == 0)
        return AIRY_ERR_INVALID_PARAM;
    int len = snprintf(buf, cap, "%s/" PROV_STORE_FILE, dir);
    if (len <= 0 || (size_t)len >= cap)
        return AIRY_ERR_INVALID_PARAM;
    return 0;
}

static cJSON *store_new_doc(void)
{
    cJSON *doc = cJSON_CreateObject();
    if (!doc)
        return NULL;
    cJSON_AddNumberToObject(doc, "version", 1);
    cJSON_AddArrayToObject(doc, "providers");
    cJSON_AddArrayToObject(doc, "deleted");
    return doc;
}

/* strict=1 时损坏文件报错且不覆盖；strict=0（启动/重载叠加）只告警跳过。 */
static int store_load(const char *path, int strict, cJSON **out_doc, char **out_raw,
                      int *out_existed, char *err, size_t cap)
{
    *out_doc = NULL;
    if (out_raw)
        *out_raw = NULL;
    if (out_existed)
        *out_existed = 0;

    char *raw = NULL;
    size_t raw_len = 0;
    int rc = airy_io_read_file(path, &raw, &raw_len);
    if (rc != 0) {
        *out_doc = store_new_doc();
        return *out_doc ? 0 : AIRY_ERR_OUT_OF_MEMORY;
    }
    if (out_existed)
        *out_existed = 1;
    if (out_raw)
        *out_raw = raw;
    cJSON *doc = cJSON_Parse(raw);
    if (!doc || !cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        if (strict) {
            if (err && cap)
                snprintf(err, cap, "provider store %s is corrupt", path);
            if (out_raw) {
                AIRY_FREE(raw);
                *out_raw = NULL;
            } else {
                AIRY_FREE(raw);
            }
            return AIRY_ERR_STATE_ERROR;
        }
        SVC_LOG_WARN("C-L02: SVC: PROV-STORE-CORRUPT %s ignored on overlay", path);
        AIRY_FREE(raw);
        return 0;
    }
    if (!out_raw)
        AIRY_FREE(raw);
    *out_doc = doc;
    return 0;
}

static const char *env_line_eq(const char *q, const char *le)
{
    for (const char *s = q; s < le && *s != '\n'; ++s) {
        if (*s == '=')
            return s;
    }
    return NULL;
}

static int env_line_matches(const char *p, size_t llen, const char *key, size_t klen)
{
    const char *q = p;
    const char *le = p + llen;
    while (q < le && (*q == ' ' || *q == '\t'))
        ++q;
    if (q >= le || *q == '#' || *q == '\n' || *q == '\r')
        return 0;
    const char *eq = env_line_eq(q, le);
    if (!eq)
        return 0;
    const char *ke = eq;
    while (ke > q && (ke[-1] == ' ' || ke[-1] == '\t'))
        --ke;
    return (size_t)(ke - q) == klen && strncmp(q, key, klen) == 0;
}

static void env_write_kv(char *out, size_t *olen, const char *key, size_t klen, const char *val,
                         size_t vlen)
{
    AIRY_MEMCPY(out + *olen, key, klen);
    *olen += klen;
    out[(*olen)++] = '=';
    AIRY_MEMCPY(out + *olen, val, vlen);
    *olen += vlen;
    out[(*olen)++] = '\n';
}

static int secrets_rewrite(const char *old, size_t old_len, const char *key, const char *val,
                           char *out, size_t *out_len)
{
    size_t klen = strlen(key);
    size_t vlen = val ? strlen(val) : 0;
    int replaced = 0;
    size_t olen = 0;
    const char *p = old ? old : "";
    const char *end = p + old_len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) + 1 : (size_t)(end - p);
        if (!env_line_matches(p, llen, key, klen)) {
            AIRY_MEMCPY(out + olen, p, llen);
            olen += llen;
        } else if (val && !replaced) {
            env_write_kv(out, &olen, key, klen, val, vlen);
            replaced = 1;
        } else {
            replaced = 1;
        }
        p += llen;
    }
    if (val && !replaced) {
        if (olen > 0 && out[olen - 1] != '\n')
            out[olen++] = '\n';
        env_write_kv(out, &olen, key, klen, val, vlen);
    }
    *out_len = olen;
    return replaced;
}

static int secrets_env_write(const char *dir, const char *key, const char *val)
{
    char path[1024];
    int plen = snprintf(path, sizeof(path), "%s/secrets.env", dir);
    if (plen <= 0 || (size_t)plen >= sizeof(path))
        return AIRY_ERR_IO;

    char *old = NULL;
    size_t old_len = 0;
    if (airy_io_read_file(path, &old, &old_len) != 0) {
        old = NULL;
        old_len = 0;
    }
    size_t cap = old_len + strlen(key) + (val ? strlen(val) : 0) + 16;
    char *out = (char *)AIRY_MALLOC(cap);
    if (!out) {
        AIRY_FREE(old);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    size_t olen = 0;
    int replaced = secrets_rewrite(old, old_len, key, val, out, &olen);
    AIRY_FREE(old);
    if (!val && !replaced) {
        AIRY_FREE(out);
        return 0;
    }
    int wrc = airy_io_write_file(path, out, olen);
    AIRY_FREE(out);
    if (wrc != 0)
        return AIRY_ERR_IO;
#ifndef _WIN32
    (void)chmod(path, 0600);
#endif
    return 0;
}

static int store_write(const char *path, cJSON *doc)
{
    char *dump = cJSON_Print(doc);
    if (!dump)
        return AIRY_ERR_OUT_OF_MEMORY;
    size_t len = strlen(dump);
    char *with_nl = (char *)AIRY_MALLOC(len + 2);
    if (!with_nl) {
        AIRY_FREE(dump);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    AIRY_MEMCPY(with_nl, dump, len);
    with_nl[len] = '\n';
    with_nl[len + 1] = '\0';
    AIRY_FREE(dump);
    int rc = airy_io_write_file(path, with_nl, len + 1);
    AIRY_FREE(with_nl);
    return rc == 0 ? 0 : AIRY_ERR_IO;
}

static void store_rollback(const char *path, const char *old_raw, size_t old_len)
{
    if (old_raw && old_len > 0) {
        if (airy_io_write_file(path, old_raw, old_len) != 0)
            SVC_LOG_WARN("C-L02: SVC: PROV-STORE-ROLLBACK failed for %s", path);
    } else {
        remove(path);
    }
}

static cJSON *doc_array(cJSON *doc, const char *key)
{
    cJSON *arr = cJSON_GetObjectItem(doc, key);
    if (!arr || !cJSON_IsArray(arr)) {
        if (arr)
            cJSON_DeleteItemFromObject(doc, key);
        arr = cJSON_AddArrayToObject(doc, key);
    }
    return arr;
}

static int tombstoned(cJSON *del, const char *name)
{
    if (!del || !cJSON_IsArray(del) || !name)
        return 0;
    int n = cJSON_GetArraySize(del);
    for (int i = 0; i < n; ++i) {
        cJSON *it = cJSON_GetArrayItem(del, i);
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, name) == 0)
            return 1;
    }
    return 0;
}

static void arr_remove_string(cJSON *arr, const char *val)
{
    if (!arr || !cJSON_IsArray(arr) || !val)
        return;
    for (int i = cJSON_GetArraySize(arr) - 1; i >= 0; --i) {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, val) == 0) {
            cJSON *d = cJSON_DetachItemFromArray(arr, i);
            cJSON_Delete(d);
        }
    }
}

static void entry_attach_env(provider_config_t *out, const char *env)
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

static void entry_attach_models(provider_config_t *out, cJSON *it)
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
    const char *name = jstr(it, "id");
    if (!name || !name[0])
        name = jstr(it, "name");
    if (!prov_id_ok(name))
        return -1;
    const char *base = jstr(it, "base_url");
    const char *fmt = jstr(it, "api_format");
    out->name = AIRY_STRDUP(name);
    out->api_base = AIRY_STRDUP(base ? base : "");
    out->api_format = AIRY_STRDUP(fmt && fmt[0] ? fmt : "chat");
    entry_attach_env(out, jstr(it, "api_key_env"));
    entry_attach_models(out, (cJSON *)it);
    if (!out->name || !out->api_base || !out->api_format) {
        provider_config_clear(out);
        return -1;
    }
    return 0;
}

static void filter_tombstones(provider_config_t *provs, size_t *n, cJSON *del)
{
    if (!provs || *n == 0 || !del || !cJSON_IsArray(del))
        return;
    size_t keep = 0;
    for (size_t i = 0; i < *n; ++i) {
        if (provs[i].name && tombstoned(del, provs[i].name)) {
            provider_config_clear(&provs[i]);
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

int llm_prov_store_apply(provider_config_t **provs, size_t *prov_n)
{
    if (!provs || !prov_n)
        return AIRY_ERR_INVALID_PARAM;
    char path[1024];
    if (llm_prov_store_path(path, sizeof(path)) != 0)
        return 0;
    cJSON *doc = NULL;
    int rc = store_load(path, 0, &doc, NULL, NULL, NULL, 0);
    if (rc != 0 || !doc)
        return rc;
    filter_tombstones(*provs, prov_n, cJSON_GetObjectItem(doc, "deleted"));
    size_t mn = 0;
    provider_config_t *managed = build_managed(doc, &mn);
    merge_managed(provs, prov_n, managed, mn);
    free_provider_configs(managed, mn);
    cJSON_Delete(doc);
    return 0;
}

static int entry_matches_model(cJSON *it, const char *model_want)
{
    if (!model_want)
        return 0;
    cJSON *ms = cJSON_GetObjectItem(it, "models");
    if (!ms || !cJSON_IsArray(ms))
        return 0;
    int mc = cJSON_GetArraySize(ms);
    for (int j = 0; j < mc; ++j) {
        cJSON *mv = cJSON_GetArrayItem(ms, j);
        if (cJSON_IsString(mv) && mv->valuestring && strcmp(mv->valuestring, model_want) == 0)
            return 1;
    }
    return 0;
}

static int find_entry(cJSON *arr, const char *id, const char *model_want, const char **out_id,
                      int *out_idx)
{
    int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n; ++i) {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(it))
            continue;
        const char *eid = jstr(it, "id");
        if (!eid || !eid[0])
            eid = jstr(it, "name");
        if (!eid)
            continue;
        int hit = (id && strcmp(eid, id) == 0) || entry_matches_model(it, model_want);
        if (!hit)
            continue;
        if (out_id)
            *out_id = eid;
        if (out_idx)
            *out_idx = i;
        return 1;
    }
    return 0;
}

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
        if (svc->default_model[0] && strcmp(svc->default_model, m) == 0) {
            if (err && cap)
                snprintf(err, cap, "model '%s' is in use by default_model", m);
            return AIRY_ERR_INVALID_PARAM;
        }
        for (unsigned r = 0; r < SVC_SLOT_N; ++r) {
            const char *v = svc_slot_get(&svc->slots, r);
            if (v && v[0] && strcmp(v, m) == 0) {
                if (err && cap)
                    snprintf(err, cap, "model '%s' is in use by slot %s", m, svc_slot_name(r));
                return AIRY_ERR_INVALID_PARAM;
            }
        }
    }
    return 0;
}

static int reload_or_rollback(llm_service_t *svc, const char *path, const char *old_raw,
                              size_t old_len, char *err, size_t cap)
{
    int rrc = llm_service_reload(svc);
    if (rrc == 0)
        return 0;
    store_rollback(path, old_raw, old_len);
    if (err && cap)
        snprintf(err, cap, "provider reload rejected (rc=%d)", rrc);
    return AIRY_ERR_STATE_ERROR;
}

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

static int parse_identity(const cJSON *config, save_req_t *r, char *err, size_t cap)
{
    const char *id = jstr(config, "id");
    if (!id || !id[0])
        id = jstr(config, "name");
    if (!prov_id_ok(id)) {
        if (err && cap)
            snprintf(err, cap, "provider id missing or invalid (allowed [A-Za-z0-9._-], max %d)",
                     PROV_ID_MAX);
        return AIRY_ERR_INVALID_PARAM;
    }
    r->id = id;
    const char *display = jstr(config, "name");
    r->display = (display && display[0]) ? display : id;
    const char *type = jstr(config, "type");
    r->type = (type && type[0]) ? type : "openai";
    if (strlen(r->type) > 63) {
        if (err && cap)
            snprintf(err, cap, "provider type too long");
        return AIRY_ERR_INVALID_PARAM;
    }
    return 0;
}

static int parse_connection(const cJSON *config, save_req_t *r, char *err, size_t cap)
{
    const char *raw_url = jstr_alt(config, "baseUrl", "base_url");
    if (base_url_norm(raw_url, r->base_url, sizeof(r->base_url)) != 0) {
        if (err && cap)
            snprintf(err, cap, "baseUrl must be an http(s) URL without spaces");
        return AIRY_ERR_INVALID_PARAM;
    }
    const char *api_key = jstr_alt(config, "apiKey", "api_key");
    r->api_key = api_key;
    if (api_key && api_key[0] && !api_key_ok(api_key)) {
        if (err && cap)
            snprintf(err, cap, "invalid apiKey");
        return AIRY_ERR_INVALID_PARAM;
    }
    const char *explicit_fmt = jstr_alt(config, "apiFormat", "api_format");
    r->fmt = map_api_format(r->type, explicit_fmt);
    if (!r->fmt) {
        if (err && cap)
            snprintf(err, cap, "unsupported api_format (want chat|messages|local)");
        return AIRY_ERR_INVALID_PARAM;
    }
    r->local = (strcmp(r->fmt, "local") == 0);
    return 0;
}

static void models_add_unique(save_req_t *r, const char *m)
{
    if (!m || r->mn >= PROV_MAX_MODELS)
        return;
    for (size_t k = 0; k < r->mn; ++k) {
        if (strcmp(r->models[k], m) == 0)
            return;
    }
    r->models[r->mn++] = m;
}

static void collect_config_models(const cJSON *config, save_req_t *r)
{
    const char *m0 = jstr(config, "model");
    if (m0 && m0[0])
        models_add_unique(r, m0);
    cJSON *marr = cJSON_GetObjectItem((cJSON *)config, "models");
    if (!marr || !cJSON_IsArray(marr))
        return;
    int mc = cJSON_GetArraySize(marr);
    for (int i = 0; i < mc && r->mn < PROV_MAX_MODELS; ++i) {
        cJSON *mv = cJSON_GetArrayItem(marr, i);
        if (cJSON_IsString(mv) && mv->valuestring)
            models_add_unique(r, mv->valuestring);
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
        if (!model_id_ok(r->models[i])) {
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
    rc = parse_connection(config, r, err, cap);
    if (rc != 0)
        return rc;
    collect_config_models(config, r);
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

static int models_owned_elsewhere(const llm_service_t *svc, const save_req_t *r, char *err,
                                  size_t cap)
{
    if (!svc->registry)
        return 0;
    for (size_t i = 0; i < r->mn; ++i) {
        const provider_t *owner = provider_registry_find(svc->registry, r->models[i]);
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

static void save_capture_old_env(save_ctx_t *c, cJSON *providers)
{
    c->old_env = NULL;
    if (c->idx < 0)
        return;
    const char *env = jstr(cJSON_GetArrayItem(providers, c->idx), "api_key_env");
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
    if (llm_prov_store_path(c->path, sizeof(c->path)) != 0) {
        if (err && cap)
            snprintf(err, cap, "provider store path unavailable");
        return AIRY_ERR_STATE_ERROR;
    }
    int existed = 0;
    int rc = store_load(c->path, 1, &c->doc, &c->old_raw, &existed, err, cap);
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
    cJSON *providers = doc_array(c->doc, "providers");
    cJSON *deleted = doc_array(c->doc, "deleted");
    if (!providers || !deleted) {
        save_ctx_free(c);
        if (err && cap)
            snprintf(err, cap, "out of memory");
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    (void)deleted;
    const char *found_id = NULL;
    find_entry(providers, c->req.id, NULL, &found_id, &c->idx);
    save_capture_old_env(c, providers);
    return 0;
}

static int save_resolve_secret(llm_service_t *svc, save_ctx_t *c, char *err, size_t cap)
{
    int rc = resolve_env(&c->req, c->old_env, c->env_buf, sizeof(c->env_buf), &c->env_key,
                         &c->key_to_write, err, cap);
    if (rc != 0)
        return rc;
    rc = models_owned_elsewhere(svc, &c->req, err, cap);
    if (rc != 0)
        return rc;
    if (!c->req.local && c->key_to_write) {
        if (secrets_env_write(c->dir, c->env_key, c->key_to_write) != 0) {
            if (err && cap)
                snprintf(err, cap, "failed to write secrets.env");
            return AIRY_ERR_IO;
        }
    }
    return 0;
}

static int save_upsert_entry(cJSON *providers, cJSON *deleted, const save_req_t *r, int idx,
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
    arr_remove_string(deleted, r->id);
    return 0;
}

static int save_commit(llm_service_t *svc, save_ctx_t *c, char *err, size_t cap)
{
    cJSON *providers = cJSON_GetObjectItem(c->doc, "providers");
    cJSON *deleted = cJSON_GetObjectItem(c->doc, "deleted");
    int rc = save_upsert_entry(providers, deleted, &c->req, c->idx, c->env_key);
    if (rc != 0) {
        save_ctx_free(c);
        return rc;
    }
    rc = store_write(c->path, c->doc);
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
        (void)secrets_env_write(c->dir, old_env_copy, NULL);
    }
    rc = reload_or_rollback(svc, c->path, c->old_raw, c->old_len, err, cap);
    AIRY_FREE(c->old_raw);
    c->old_raw = NULL;
    return rc;
}

static void save_emit_result(const save_ctx_t *c, char **out_json)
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

int llm_prov_store_save(llm_service_t *svc, const cJSON *config, char **out_json, char *err,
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
    rc = save_resolve_secret(svc, &c, err, cap);
    if (rc != 0) {
        save_ctx_free(&c);
        return rc;
    }
    rc = save_commit(svc, &c, err, cap);
    if (rc != 0)
        return rc;
    save_emit_result(&c, out_json);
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

static void resolve_target_from_store(cJSON *providers, const char *provider_id,
                                      const char *model_want, char *target, size_t cap)
{
    int idx = -1;
    const char *mid = NULL;
    if (find_entry(providers, provider_id, NULL, &mid, &idx) && mid)
        AIRY_STRNCPY_TERM(target, mid, cap);
    if (!target[0]) {
        mid = NULL;
        idx = -1;
        if (find_entry(providers, NULL, model_want, &mid, &idx) && mid)
            AIRY_STRNCPY_TERM(target, mid, cap);
    }
}

static void resolve_target_registry(const llm_service_t *svc, const char *provider_id,
                                    const char *model_want, char *target, size_t cap)
{
    if (!svc->registry)
        return;
    reg_collect_t tmp;
    AIRY_MEMSET(&tmp, 0, sizeof(tmp));
    tmp.target = provider_id;
    provider_reg_walk(svc->registry, reg_collect_cb, &tmp);
    if (tmp.found) {
        AIRY_STRNCPY_TERM(target, provider_id, cap);
        return;
    }
    const provider_t *owner = provider_registry_find(svc->registry, model_want);
    if (owner && owner->name)
        AIRY_STRNCPY_TERM(target, owner->name, cap);
}

static void resolve_target(const llm_service_t *svc, cJSON *providers, const char *provider_id,
                           const char *model_want, char *target, size_t cap)
{
    resolve_target_from_store(providers, provider_id, model_want, target, cap);
    if (!target[0])
        resolve_target_registry(svc, provider_id, model_want, target, cap);
}

static void collect_delete_refs(const llm_service_t *svc, cJSON *providers, const char *target,
                                reg_collect_t *refs)
{
    const char *mid = NULL;
    int idx = -1;
    cJSON *ent = find_entry(providers, target, NULL, &mid, &idx) && idx >= 0
                     ? cJSON_GetArrayItem(providers, idx)
                     : NULL;
    collect_models(target, ent, refs);
    if (!svc->registry)
        return;
    reg_collect_t rr;
    AIRY_MEMSET(&rr, 0, sizeof(rr));
    rr.target = target;
    provider_reg_walk(svc->registry, reg_collect_cb, &rr);
    for (size_t i = 0; i < rr.n && refs->n < PROV_MAX_MODELS; ++i) {
        if (!model_in_list(refs, rr.models[i]))
            refs->models[refs->n++] = rr.models[i];
    }
    if (rr.found)
        refs->found = 1;
}

static void remove_target_entries(cJSON *providers, const char *target, char *old_env_buf,
                                  size_t cap, int *had_env)
{
    for (int i = cJSON_GetArraySize(providers) - 1; i >= 0; --i) {
        cJSON *it = cJSON_GetArrayItem(providers, i);
        if (!it || !cJSON_IsObject(it))
            continue;
        const char *eid = jstr(it, "id");
        if (!eid || !eid[0])
            eid = jstr(it, "name");
        if (!eid || strcmp(eid, target) != 0)
            continue;
        const char *env = jstr(it, "api_key_env");
        if (env && env[0]) {
            AIRY_STRNCPY_TERM(old_env_buf, env, cap);
            *had_env = 1;
        }
        cJSON *d = cJSON_DetachItemFromArray(providers, i);
        cJSON_Delete(d);
    }
}

static void delete_emit_result(const char *target, char **out_json)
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

static int delete_commit_store(llm_service_t *svc, const char *path, const char *dir, cJSON *doc,
                               char *old_raw, size_t old_len, const char *old_env_buf,
                               int had_env, char *err, size_t cap)
{
    int rc = store_write(path, doc);
    cJSON_Delete(doc);
    if (rc != 0) {
        if (err && cap)
            snprintf(err, cap, "failed to write provider store");
        AIRY_FREE(old_raw);
        return rc;
    }
    rc = reload_or_rollback(svc, path, old_raw, old_len, err, cap);
    AIRY_FREE(old_raw);
    if (rc != 0)
        return rc;
    if (had_env && old_env_buf[0])
        (void)secrets_env_write(dir, old_env_buf, NULL);
    return 0;
}

static int delete_prepare_target(llm_service_t *svc, cJSON *providers, const char *provider_id,
                                 char *target, size_t tcap, char *err, size_t cap)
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
    cJSON *providers = doc_array(doc, "providers");
    cJSON *deleted = doc_array(doc, "deleted");
    if (!providers || !deleted) {
        cJSON_Delete(doc);
        AIRY_FREE(old_raw);
        if (err && cap)
            snprintf(err, cap, "out of memory");
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    char target[PROV_ID_MAX + 1] = {0};
    int rc = delete_prepare_target(svc, providers, provider_id, target, sizeof(target), err, cap);
    if (rc != 0) {
        cJSON_Delete(doc);
        AIRY_FREE(old_raw);
        return rc;
    }
    reg_collect_t refs;
    collect_delete_refs(svc, providers, target, &refs);
    rc = check_refs(svc, &refs, err, cap);
    if (rc != 0) {
        cJSON_Delete(doc);
        AIRY_FREE(old_raw);
        return rc;
    }
    char old_env_buf[PROV_ENV_MAX + 1] = {0};
    int had_env = 0;
    remove_target_entries(providers, target, old_env_buf, sizeof(old_env_buf), &had_env);
    if (!tombstoned(deleted, target))
        cJSON_AddItemToArray(deleted, cJSON_CreateString(target));
    rc = delete_commit_store(svc, path, dir, doc, old_raw, old_len, old_env_buf, had_env, err,
                             cap);
    if (rc != 0)
        return rc;
    delete_emit_result(target, out_json);
    return 0;
}

static int delete_prepare_path(const char **dir, char *path, size_t pcap, char *err, size_t cap)
{
    *dir = airy_config_dir();
    if (!*dir || !(*dir)[0] || llm_prov_store_path(path, pcap) != 0) {
        if (err && cap)
            snprintf(err, cap, "config directory unavailable");
        return AIRY_ERR_STATE_ERROR;
    }
    return 0;
}

int llm_prov_store_delete(llm_service_t *svc, const char *provider_id, char **out_json,
                          char *err, size_t cap)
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
    rc = delete_prepare_path(&dir, path, sizeof(path), err, cap);
    if (rc != 0)
        return rc;
    char *old_raw = NULL;
    int existed = 0;
    cJSON *doc = NULL;
    rc = store_load(path, 1, &doc, &old_raw, &existed, err, cap);
    if (rc != 0 || !doc)
        return rc != 0 ? rc : AIRY_ERR_STATE_ERROR;
    size_t old_len = old_raw ? strlen(old_raw) : 0;
    return delete_perform(svc, doc, provider_id, path, dir, old_raw, old_len, out_json, err, cap);
}
