/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file methods_int.h
 * @brief llm_d rpc 域 methods 拆分共享契约头。
 *
 * 2026-12-16 G24 域拆分（787 行 methods.c → 四 TU）：
 *   - methods.c        模型/槽位/嵌入/分词/健康/统计/complete
 *   - methods_err.c    错误文案映射、重试分类与 JSON 直发
 *   - methods_probe.c  probe 连通性探测域
 *   - methods_stream.c complete_stream 流式域（RS 帧与阻塞发送）
 * 拆件新增 .c 统一经本头取得依赖，不直接包含 llm_d_internal.h 等高扇入
 * 内部头，避免其 src 面扇入突破 G13 上限 5。
 */

#ifndef AIRY_RT_LLM_RPC_METHODS_INT_H
#define AIRY_RT_LLM_RPC_METHODS_INT_H

#include "airy_memory.h"
#include "airy_time.h"
#include "err_class.h"
#include "error.h"
#include "svc_llm_d.h"
#include "llm_d_internal.h"
#include "airy_prov/provider_base.h"
#include "airy_prov/prov_diag.h"
#include "airy_prov/prov_breaker.h"
#include "airy_prov/provider_http.h"
#include "airy_prov/secrets.h"
#include "response.h"
#include "router/core/llm_rtr_health.h"
#include "token.h"
#include "token_standard.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "daemon_main.h"
#include "platform.h"

/* 服务层 JSON 文本直发：root 所有权移交 jsonrpc_build_success，此处不得
 * 再 delete。 */
void send_svc_json(char *json, int id, airy_sock_t fd, const char *err, const char *bad);

/* B1-d：失败面文案 = AIRY_ERR_* 映射 + 本线程上游诊断片段（若有）。 */
const char *llm_fail_msg(int ret, char *buf, size_t buf_len);

/* R-4：只有瞬态错误才值得外层重试。确定性失败（鉴权/模型/参数）重试只会
 * 把一次请求放大成 4 × 5 次打点风暴，拖慢报错并可能触发 provider 风控。 */
static inline int llm_retryable(int ret)
{
    switch (ret) {
    case AIRY_ERR_LLM_AUTH_FAIL:
    case AIRY_ERR_LLM_INVALID_MODEL:
    case AIRY_ERR_LLM_NO_PROVIDER:
    case AIRY_ERR_LLM_CONTEXT_LEN:
    case AIRY_ERR_LLM_TOKEN_LIMIT:
    case AIRY_ERR_LLM_BAD_REQUEST:
    case AIRY_ERR_INVALID_PARAM:
    case AIRY_ERR_NOT_SUPPORTED:
    case AIRY_ERR_CANCELED:
        return 0;
    default:
        return 1;
    }
}

#endif /* AIRY_RT_LLM_RPC_METHODS_INT_H */
