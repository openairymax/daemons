/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file compress.c
 * @brief 提示词压缩实现（见 compress.h）。
 *
 * L1 规则裁剪（默认开）→ L2 抽取式摘要（默认关，须过 A/B 门禁再灰度）→
 * L3 LLM 摘要（默认关，经注入式摘要器接 llm.complete，与 L2 共用 A/B 门禁，
 * fail-closed；摘要器失败或不省 token 时回滚）。L2/L3 门禁判定见
 * mem_compress_gate_pass。压缩产物与原始条目映射保留于台账（ref_id），
 * 可经 ledger.history 回放。句子/词频与分层阶段实现分置 compress_text.c、
 * compress_stages.c。
 */

#include "compress_internal.h"

#include "airy_memory.h"
#include "token.h"

#include <string.h>

/* ─── L2 A/B 门禁 ─────────────────────────────────────────────────────── */

int mem_compress_gate_pass(const compress_gate_t *gate)
{
    if (!gate)
        return 0; /* fail-closed：无门禁输入不放行 */
    if (!gate->grayscale_enabled)
        return 0;
    if (!(gate->acr >= 0.0) || gate->acr > 1.0)
        return 0; /* 负数 / NaN / 越界 → 数据不可用 */
    if (!(gate->ttft_ms >= 0.0))
        return 0;
    if (gate->acr < COMPRESS_GATE_MIN_ACR)
        return 0;
    if (gate->ttft_ms > COMPRESS_GATE_MAX_TTFT_MS)
        return 0;
    return 1;
}

static void cmp_drop(cmp_ctx_t *x)
{
    size_t i;

    if (x->repl) {
        for (i = 0; i < x->count; i++)
            AIRY_FREE(x->repl[i]);
    }
    if (x->plans) {
        for (i = 0; i < x->nplans; i++)
            AIRY_FREE(x->plans[i].entry_id);
    }
    AIRY_FREE(x->plans);
    AIRY_FREE(x->act);
    AIRY_FREE(x->repl);
    AIRY_FREE(x->hashes);
    AIRY_FREE(x->tokens);
    AIRY_FREE(x->turn_of);
    if (x->counter)
        airy_token_counter_destroy(x->counter);
    x->act = NULL;
    x->repl = NULL;
    x->hashes = NULL;
    x->tokens = NULL;
    x->plans = NULL;
    x->turn_of = NULL;
    x->counter = NULL;
    x->nplans = 0;
}

static void cmp_release(cmp_ctx_t *x)
{
    size_t i;

    for (i = 0; i < x->count; i++)
        AIRY_FREE(x->repl[i]);
    AIRY_FREE(x->act);
    AIRY_FREE(x->repl);
    AIRY_FREE(x->hashes);
    AIRY_FREE(x->tokens);
    AIRY_FREE(x->turn_of);
    airy_token_counter_destroy(x->counter);
}

/* 默认配置：L2/L3 与灰度门禁默认关（fail-closed，须过 A/B 门禁再灰度）。 */
static const compress_config_t cmp_defaults = {
    .max_tool_tokens = COMPRESS_DEFAULT_MAX_TOOL_TOKENS,
    .max_turns = COMPRESS_DEFAULT_MAX_TURNS,
    .l1_enabled = 1,
    .l2_enabled = 0, /* 默认关：高风险改写须过 A/B 门禁再灰度 */
    .dedup = 1,
    .gate = { .grayscale_enabled = 0, .acr = -1.0, .ttft_ms = -1.0 },
    .l3_enabled = 0,      /* 默认关：兜底层同须门禁放行 + 摘要器就位 */
    .summarize_fn = NULL, /* NULL → L3 不参与 */
    .summarize_ud = NULL,
};

static void cmp_cfg(compress_config_t *dc, const compress_config_t *cfg)
{
    *dc = cmp_defaults;
    if (!cfg)
        return;
    if (cfg->max_tool_tokens > 0)
        dc->max_tool_tokens = cfg->max_tool_tokens;
    if (cfg->max_turns > 0)
        dc->max_turns = cfg->max_turns;
    dc->l1_enabled = cfg->l1_enabled;
    dc->l2_enabled = cfg->l2_enabled;
    dc->dedup = cfg->dedup;
    dc->gate = cfg->gate;
    dc->l3_enabled = cfg->l3_enabled;
    dc->summarize_fn = cfg->summarize_fn;
    dc->summarize_ud = cfg->summarize_ud;
}

static int cmp_bufs(cmp_ctx_t *x, mem_ledger_t *ledger)
{
    x->act = AIRY_CALLOC(x->count, sizeof(int));
    x->repl = AIRY_CALLOC(x->count, sizeof(char *));
    x->hashes = AIRY_CALLOC(x->count, sizeof(uint64_t));
    x->tokens = AIRY_CALLOC(x->count, sizeof(size_t));
    x->plans = AIRY_CALLOC(x->count, sizeof(compress_plan_item_t));
    /* 计数模型与台账同源（声明注入；ledger 为空 → 默认模型） */
    x->counter = airy_token_counter_create(mem_ledger_tfam(ledger));
    if (x->act && x->repl && x->hashes && x->tokens && x->plans && x->counter)
        return AIRY_SUCCESS;
    cmp_drop(x);
    return AIRY_ERR_OUT_OF_MEMORY;
}

/* 条目 token：显式优先，否则 token_standard 估算；同时定位最后一条 user。 */
static void cmp_tokens(cmp_ctx_t *x, size_t *used)
{
    size_t sum = 0;
    size_t i;

    for (i = 0; i < x->count; i++) {
        if (x->ents[i].token_in > 0)
            x->tokens[i] = x->ents[i].token_in;
        else
            x->tokens[i] = x->ents[i].text
                               ? airy_token_counter_count(x->counter, x->ents[i].text)
                               : 0;
        sum += x->tokens[i];
        if (x->ents[i].entry_type == LEDGER_ENTRY_USER)
            x->cur_user = (int)i;
    }
    *used = sum;
}

/* 轮边界：user 条目即一轮起点（含后续同轮 assistant/tool_result）。 */
static int cmp_turns(cmp_ctx_t *x)
{
    int cur = 0;
    size_t i;

    x->turn_of = AIRY_CALLOC(x->count, sizeof(int));
    if (!x->turn_of) {
        cmp_drop(x);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    for (i = 0; i < x->count; i++) {
        if (x->ents[i].entry_type == LEDGER_ENTRY_USER)
            cur++;
        x->turn_of[i] = cur;
    }
    x->turns = cur;
    return AIRY_SUCCESS;
}

/* 条目是否不进重组上下文：DROP/DEDUP 剔除；L3 折叠条目（SUMMARIZE 且
 * 无 repl）已被压缩块替代表达。 */
static int cmp_excluded(const cmp_ctx_t *x, size_t i)
{
    return x->act[i] == COMPRESS_ACTION_DROP || x->act[i] == COMPRESS_ACTION_DEDUP ||
           (x->act[i] == COMPRESS_ACTION_SUMMARIZE && !x->repl[i]);
}

/* 组装 actions 与重组上下文。 */
static int cmp_build(cmp_ctx_t *x, char **out_ctx)
{
    size_t ctx_len = 1;
    char *ctx;
    const char *piece;
    size_t i;

    for (i = 0; i < x->count; i++) {
        if (cmp_excluded(x, i))
            continue;
        piece = x->repl[i] ? x->repl[i] : (x->ents[i].text ? x->ents[i].text : "");
        ctx_len += strlen(piece) + 1;
    }
    ctx = AIRY_MALLOC(ctx_len);
    if (!ctx) {
        cmp_drop(x);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    ctx[0] = '\0';
    for (i = 0; i < x->count; i++) {
        /* 动作记录先行：DROP/DEDUP/折叠 SUMMARIZE 也须返回（调用方据此 mark/审计） */
        if (x->act[i] != COMPRESS_ACTION_NONE) {
            x->plans[x->nplans].entry_id = AIRY_STRDUP(x->ents[i].entry_id);
            x->plans[x->nplans].entry_type = x->ents[i].entry_type;
            x->plans[x->nplans].action = x->act[i];
            x->nplans++;
        }
        if (cmp_excluded(x, i))
            continue; /* 不进重组上下文 */
        piece = x->repl[i] ? x->repl[i] : (x->ents[i].text ? x->ents[i].text : "");
        if (ctx[0])
            strncat(ctx, "\n", 1);
        strncat(ctx, piece, strlen(piece));
    }
    *out_ctx = ctx;
    return AIRY_SUCCESS;
}

static size_t cmp_saved(const cmp_ctx_t *x, const char *ctx, size_t used)
{
    size_t new_tok;

    if (x->saved == 0)
        return 0;
    new_tok = airy_token_counter_count(x->counter, ctx);
    return used > new_tok ? used - new_tok : x->saved;
}

static void cmp_emit(cmp_ctx_t *x, char *ctx, size_t saved, char **out_context,
                     size_t *out_saved, compress_plan_item_t **out_plans, size_t *out_count)
{
    size_t i;

    if (out_context)
        *out_context = ctx;
    else
        AIRY_FREE(ctx);
    if (out_saved)
        *out_saved = saved;
    if (out_plans) {
        *out_plans = x->plans;
    } else {
        for (i = 0; i < x->nplans; i++)
            AIRY_FREE(x->plans[i].entry_id);
        AIRY_FREE(x->plans);
    }
    if (out_count)
        *out_count = x->nplans;
}

int mem_compress_plan(mem_ledger_t *ledger, const char *session_id,
                      const compress_entry_in_t *entries, size_t count,
                      const compress_config_t *cfg,
                      char **out_context, size_t *out_saved_tokens,
                      compress_plan_item_t **out_actions, size_t *out_action_count)
{
    cmp_ctx_t x;
    size_t used = 0;
    char *ctx = NULL;
    size_t saved;
    int err;

    if (!entries && count > 0)
        return AIRY_ERR_INVALID_PARAM;
    if (out_context) *out_context = NULL;
    if (out_saved_tokens) *out_saved_tokens = 0;
    if (out_actions) *out_actions = NULL;
    if (out_action_count) *out_action_count = 0;

    AIRY_MEMSET(&x, 0, sizeof(x));
    x.ents = entries;
    x.count = count;
    x.cur_user = -1;
    cmp_cfg(&x.cfg, cfg);
    if (count == 0)
        return AIRY_SUCCESS; /* 空窗口 → 无压缩 */

    err = cmp_bufs(&x, ledger);
    if (err == AIRY_SUCCESS)
        err = cmp_turns(&x);
    if (err != AIRY_SUCCESS)
        return err;

    cmp_tokens(&x, &used);

    cmp_l1(&x);
    cmp_l2(&x, ledger, session_id, used);
    cmp_l3(&x, ledger, session_id, used);

    err = cmp_build(&x, &ctx);
    if (err != AIRY_SUCCESS)
        return err;

    saved = cmp_saved(&x, ctx, used);
    cmp_release(&x);
    cmp_emit(&x, ctx, saved, out_context, out_saved_tokens, out_actions, out_action_count);
    return AIRY_SUCCESS;
}

void mem_compress_plan_free(char *context, compress_plan_item_t *actions, size_t action_count)
{
    AIRY_FREE(context);
    if (actions) {
        for (size_t i = 0; i < action_count; i++)
            AIRY_FREE(actions[i].entry_id);
        AIRY_FREE(actions);
    }
}
