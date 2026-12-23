/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service_prov_int.h
 * @brief Desktop provider 托管层内部共享契约（0.1.21 G24 拆件）。
 *
 * 四个实现文件（store/apply/save/del）只依赖本头，不再直接包含
 * service.h；热重载与跨域字段访问经 service 域访问器完成，避免为
 * 一处调用拉高 service.h 扇入。公开入口与返回码见 prov_store.h。
 */

#ifndef AIRY_RT_LLM_RPC_SERVICE_PROV_INT_H
#define AIRY_RT_LLM_RPC_SERVICE_PROV_INT_H

#include "airy_prov/registry.h"
#include "llm_service.h"
#include "rpc/prov_internal.h"
#include "rpc/prov_store.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROV_STORE_FILE "llm_providers.json"
#define PROV_ID_MAX 63
#define PROV_MODEL_MAX 127
#define PROV_URL_MAX 511
#define PROV_KEY_MAX 255
#define PROV_ENV_MAX 127
#define PROV_MAX_MODELS 64

/* 与 service.h 中同一符号声明保持一致（定义在 service_reload.c）。 */
int llm_service_reload(llm_service_t *svc);

/* service 域访问器：定义在 service.c / service_slots.c。 */
provider_registry_t *svc_registry(const llm_service_t *svc);
int svc_model_ref(const llm_service_t *svc, const char *model, char *err, size_t cap);

/* store.c 共享工具。 */
const char *pv_jstr(const cJSON *obj, const char *key);
const char *pv_jstr_alt(const cJSON *obj, const char *a, const char *b);
int pv_id_ok(const char *s);
int pv_model_ok(const char *s);
int pv_url_norm(const char *in, char *out, size_t cap);
int pv_key_ok(const char *s);
int pv_store_load(const char *path, int strict, cJSON **out_doc, char **out_raw,
                  int *out_existed, char *err, size_t cap);
int pv_secret_put(const char *dir, const char *key, const char *val);
int pv_store_write(const char *path, cJSON *doc);
void pv_rollback(const char *path, const char *old_raw, size_t old_len);
cJSON *pv_doc_arr(cJSON *doc, const char *key);
int pv_tombstone(cJSON *del, const char *name);
void pv_arr_del(cJSON *arr, const char *val);
int pv_find_entry(cJSON *arr, const char *id, const char *model_want, const char **out_id,
                  int *out_idx);
int pv_reload_rb(llm_service_t *svc, const char *path, const char *old_raw, size_t old_len,
                 char *err, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_LLM_RPC_SERVICE_PROV_INT_H */
