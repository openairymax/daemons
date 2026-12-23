/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service_int.h
 * @brief llm_d rpc 域 service 拆分共享契约头。
 *
 * 2026-12-16 域拆分（962 行 service.c → 核心/端点/统计/槽位）：
 *   - service.c           跨域桥、装配与生命周期
 *   - service_endpoint.c  降级位阶快照与路由端点登记
 *   - service_stats.c     自托管观测面统计快照
 *   - service_slots.c     模型列表与角色槽位读写
 * 拆件新增 .c 统一经本头取得 struct llm_service 定义与其依赖，
 * 不直接包含高扇入内部头（G13 扇入上限 5）。
 */

#ifndef AIRY_RT_LLM_RPC_SERVICE_INT_H
#define AIRY_RT_LLM_RPC_SERVICE_INT_H

#include "airy_memory.h"
#include "airy_time.h"
#include "config/pricing_api.h"
#include "error.h"
#include "router/core/llm_router.h"
#include "service.h"
#include "svc_logger.h"

#include "airy_prov/provider_base.h"
#include "airy_prov/provider_rec.h"
#include "airy_prov/prov_degrade.h"
#include "airy_prov/prov_stat.h"
#include "sync.h"

#include <cjson/cJSON.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* provider 托管层（service_prov_*.c）经此访问 service 私有状态，避免
 * 反包含 service.h 造成高扇入。 */
provider_registry_t *svc_registry(const llm_service_t *svc);
int svc_model_ref(const llm_service_t *svc, const char *model, char *err, size_t cap);

#endif /* AIRY_RT_LLM_RPC_SERVICE_INT_H */
