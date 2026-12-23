// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_prov_store.c
 * @brief Desktop provider 托管层：共享校验、存储读写与回滚（0.1.21 g7）。
 *
 * 自 1265 行单文件按职责拆为 store/apply/save/del 四件（G24）；本文件
 * 承载共用校验与 $AIRY_CONFIG_DIR/llm_providers.json、secrets.env 的
 * 原子读写与回滚，公开入口与错误码见 prov_store.h。
 */

#include "rpc/service_prov_int.h"

#include "airy_memory.h"
#include "error.h"
#include "io.h"
#include "platform_paths.h"
#include "svc_logger.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#endif

const char *pv_jstr(const cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItem((cJSON *)obj, key);
    return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}

const char *pv_jstr_alt(const cJSON *obj, const char *a, const char *b)
{
    const char *v = pv_jstr(obj, a);
    return (v && v[0]) ? v : pv_jstr(obj, b);
}

int pv_id_ok(const char *s)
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

int pv_model_ok(const char *s)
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

int pv_url_norm(const char *in, char *out, size_t cap)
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

int pv_key_ok(const char *s)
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

int prov_store_path(char *buf, size_t cap)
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
int pv_store_load(const char *path, int strict, cJSON **out_doc, char **out_raw,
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
            AIRY_FREE(raw);
            if (out_raw)
                *out_raw = NULL;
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

static int env_line_hit(const char *p, size_t llen, const char *key, size_t klen)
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
        if (!env_line_hit(p, llen, key, klen)) {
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

int pv_secret_put(const char *dir, const char *key, const char *val)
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

int pv_store_write(const char *path, cJSON *doc)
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

void pv_rollback(const char *path, const char *old_raw, size_t old_len)
{
    if (old_raw && old_len > 0) {
        if (airy_io_write_file(path, old_raw, old_len) != 0)
            SVC_LOG_WARN("C-L02: SVC: PROV-STORE-ROLLBACK failed for %s", path);
    } else {
        remove(path);
    }
}

cJSON *pv_doc_arr(cJSON *doc, const char *key)
{
    cJSON *arr = cJSON_GetObjectItem(doc, key);
    if (!arr || !cJSON_IsArray(arr)) {
        if (arr)
            cJSON_DeleteItemFromObject(doc, key);
        arr = cJSON_AddArrayToObject(doc, key);
    }
    return arr;
}

int pv_tombstone(cJSON *del, const char *name)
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

void pv_arr_del(cJSON *arr, const char *val)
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

static int entry_has_model(cJSON *it, const char *model_want)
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

int pv_find_entry(cJSON *arr, const char *id, const char *model_want, const char **out_id,
                  int *out_idx)
{
    int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n; ++i) {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(it))
            continue;
        const char *eid = pv_jstr(it, "id");
        if (!eid || !eid[0])
            eid = pv_jstr(it, "name");
        if (!eid)
            continue;
        int hit = (id && strcmp(eid, id) == 0) || entry_has_model(it, model_want);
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

int pv_reload_rb(llm_service_t *svc, const char *path, const char *old_raw, size_t old_len,
                 char *err, size_t cap)
{
    int rrc = llm_service_reload(svc);
    if (rrc == 0)
        return 0;
    pv_rollback(path, old_raw, old_len);
    if (err && cap)
        snprintf(err, cap, "provider reload rejected (rc=%d)", rrc);
    return AIRY_ERR_STATE_ERROR;
}
