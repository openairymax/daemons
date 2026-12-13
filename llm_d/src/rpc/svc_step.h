/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc_step.h
 * @brief 单次尝试的输入/落点/闭包签名（链式机制与调用适配的共同词汇）。
 *
 * 自 service_chain.h 按关注点切分（G13 扇入约束）：链式切换与调用适配两侧
 * 都要表达"这一步打谁、用什么配置、真实调用长什么样"，但适配件不需要链
 * 状态、预算与候选枚举。三者同址后，适配件只摘这一步的词汇，不必迫使链
 * 机制头跟着进入调用面。
 */

#ifndef AIRY_RT_LLM_RPC_SVC_STEP_H
#define AIRY_RT_LLM_RPC_SVC_STEP_H

#include "airy_abi.h"
#include "llm_service_types.h"
#include "airy_prov/provider_rec.h"

AIRY_ABI_BEGIN

/** 一次尝试的输入：端点与实际生效的请求配置。 */
typedef struct {
    const provider_t *prov;
    llm_request_config_t eff;
} svc_step_t;

/** 一次成功尝试的落点：计费、截断提示与语义缓存都按实际模型记账。 */
typedef struct {
    const provider_t *prov;
    char model[128];
    int max_tokens;
} svc_hit_t;

/** 真实调用闭包：由调用侧绑定 adapter，机制不感知传输。 */
typedef int (*svc_attempt_fn)(void *ctx, const svc_step_t *step, llm_response_t **out);

/** 流式首字节哨兵：返回非 0 表示已向下游下发内容，禁止再切换。 */
typedef int (*svc_sent_fn)(void *ctx);

AIRY_ABI_END

#endif /* AIRY_RT_LLM_RPC_SVC_STEP_H */
