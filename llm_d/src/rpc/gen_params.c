// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gen_params.c
 * @brief llm_d rpc 域·生成参数解析实现。
 *
 * 拆分自 service_request.c（G24 单文件行数收敛）：这四个函数只回答"下传
 * 哪个模型、多大上限、温度/核采样取谁的声明"，与选路、缓存、传输无关；
 * 独立成件后 gen_params.h 的声明与实现同址，同步/流式共用面一目了然。
 */

#include "gen_params.h"

#include "airy_memory.h"
#include "airy_prov/registry.h"
#include "svc_logger.h"

#include <stdio.h>

gen_bound_src_t gen_bound_src(int explicit_max, int resolved)
{
    if (resolved <= 0)
        return GEN_BOUND_NONE;
    if (explicit_max > 0 && explicit_max == resolved)
        return GEN_BOUND_REQ;
    return GEN_BOUND_MODEL;
}

/* 上限字段文本：未设上限记 "none" 而非 0——0 与"显式配了 0"无法区分，
 * 日志字段必须自洽，否则排障时误读为"上限被配成 0"。 */
static const char *cap_text(int cap, char *buf, size_t size)
{
    if (cap > 0)
        snprintf(buf, size, "%d", cap);
    else
        AIRY_STRNCPY_TERM(buf, "none", size);
    return buf;
}

void resolve_gen_params(const char *default_model, int default_max_tokens, const provider_t *prov,
                        const llm_request_config_t *manager, char *out_model, size_t model_size,
                        int *out_max_tokens)
{
    const char *model = (manager->model && manager->model[0]) ? manager->model : default_model;
    if (!model || !model[0])
        model = "";

    int limit = provider_registry_model_max_output(prov, model);
    if (limit <= 0)
        limit = default_max_tokens;

    int want = manager->max_tokens;
    int resolved = (limit > 0 && (want <= 0 || want > limit)) ? limit : want;
    if (resolved < 0)
        resolved = 0;

    AIRY_STRNCPY_TERM(out_model, model, model_size);
    *out_max_tokens = resolved;

    if (want > 0 && limit > 0 && want > limit) {
        SVC_LOG_WARN("C-L02: SVC: max_tokens=%d exceeds the cap (%d) of model=%s — clipped", want,
                     limit, model);
    } else if (resolved > 0) {
        char cap_buf[16];
        SVC_LOG_INFO("C-L02: SVC: max_tokens=%d resolved for model=%s (explicit=%d, cap=%s)",
                     resolved, model, want, cap_text(limit, cap_buf, sizeof(cap_buf)));
    }
}

/* 采样覆盖唯一解析点：请求显式值 > 模型条目 > 缺省（envelope 兜底）。
 * temperature 用 temperature_set 判定，显式 0 是确定性意图而非缺省；
 * top_p 沿用 ">0 才下发" 语义，0 视为未声明。 */
void resolve_sample(const provider_t *prov, const char *model, llm_request_config_t *cfg)
{
    float temp, top_p;

    prov_model_samp(prov, model, &temp, &top_p);
    if (!cfg->temperature_set && temp >= 0.0f) {
        cfg->temperature = temp;
        cfg->temperature_set = true;
    }
    if (cfg->top_p <= 0.0f && top_p > 0.0f)
        cfg->top_p = top_p;
}
