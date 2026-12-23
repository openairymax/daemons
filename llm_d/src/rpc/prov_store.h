/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file prov_store.h
 * @brief Desktop-managed provider override store (g7).
 *
 * 桌面端 LLM provider 的写入/删除经 llm.save_provider / llm.delete_provider
 * 落到 $AIRY_CONFIG_DIR/llm_providers.json，由启动与热重载链路叠加在主配置
 * 与用户 model.yaml 之上；删除以 tombstone 抑制同名下层条目。
 */

#ifndef AIRY_RT_LLM_RPC_PROV_STORE_H
#define AIRY_RT_LLM_RPC_PROV_STORE_H

#include "airy_prov/provider_config.h"

#include <cjson/cJSON.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct llm_service;

/** 托管存储文件路径；成功返回 0 并写入 buf，无配置目录返回负错误码。 */
int llm_prov_store_path(char *buf, size_t cap);

/** 把托管层叠加到已合并的 provider 列表（同名覆盖 + tombstone 删除）。 */
int llm_prov_store_apply(provider_config_t **provs, size_t *prov_n);

/**
 * 保存/更新一个桌面 provider，落盘密钥与托管 JSON 后触发热重载。
 * @return 0 成功；AIRY_ERR_INVALID_PARAM 校验失败；AIRY_ERR_IO 写盘失败；
 *         AIRY_ERR_STATE_ERROR 重载被拒
 */
int llm_prov_store_save(struct llm_service *svc, const cJSON *config, char **out_json,
                        char *err, size_t cap);

/**
 * 删除一个 provider：校验槽位/默认模型引用，写 tombstone 并触发热重载。
 * @return 0 成功；AIRY_ERR_INVALID_PARAM 未找到或仍被引用；AIRY_ERR_IO；
 *         AIRY_ERR_STATE_ERROR
 */
int llm_prov_store_delete(struct llm_service *svc, const char *provider_id, char **out_json,
                          char *err, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_LLM_RPC_PROV_STORE_H */
