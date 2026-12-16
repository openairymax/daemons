/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file compress_stages.c
 * @brief 提示词压缩分层阶段：L1 规则裁剪、L2 抽取式摘要与 L3 摘要兜底。
 */

#include "compress_internal.h"

#include "airy_memory.h"
#include "safe_utf8.h"
#include "token.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 保护规则：system / tool_def / cache_hit / 当前请求 永不压缩。 */
static int cmp_protected(const cmp_ctx_t *x, size_t i)
{
    return x->ents[i].entry_type == LEDGER_ENTRY_SYSTEM ||
           x->ents[i].entry_type == LEDGER_ENTRY_TOOL_DEF ||
           x->ents[i].entry_type == LEDGER_ENTRY_CACHE_HIT ||
           (int)i == x->cur_user;
}

/* L1-1：超轮数丢弃最早轮（保留首轮上下文 + 最近 max_turns-1 轮）。 */
static int l1_drop_turn(cmp_ctx_t *x, size_t i)
{
    int keep_tail;
    int keep_from;

    if (x->ents[i].entry_type != LEDGER_ENTRY_USER &&
        x->ents[i].entry_type != LEDGER_ENTRY_ASSISTANT &&
        x->ents[i].entry_type != LEDGER_ENTRY_TOOL_RESULT)
        return 0;
    keep_tail = (int)x->cfg.max_turns > 1 ? (int)x->cfg.max_turns - 1 : 0;
    keep_from = x->turns - keep_tail + 1; /* 最后保留轮起始号 */
    if (x->turns <= (int)x->cfg.max_turns || x->turn_of[i] <= 1 || x->turn_of[i] >= keep_from)
        return 0;
    x->act[i] = COMPRESS_ACTION_DROP;
    x->saved += x->tokens[i];
    return 1;
}

/* UTF-8 字符边界吸附（CJK-R，0.1.21 P2）：截断头/尾按纯字节比例切割，
 * 切点落在多字节字符中间会产出非法 UTF-8，而替换文本还要送入上游模型
 * 上下文。头段终点向前回退、尾段起点向后前进，至多 3 步（UTF-8 序列
 * 最长 4 字节）；pos 边界保护使非法输入下不会越界。
 * 边界吸附实现统一委托 commons safe_utf8.h（SSoT），本文件不再私藏副本。 */

/* L1-2：tool_result 超长截断（头部 + 尾部，中间占位），切点吸附 UTF-8
 * 字符边界（CJK-R）。 */
static int l1_truncate(cmp_ctx_t *x, size_t i)
{
    size_t len, head, tail, tail_from, nlen;
    char *buf;
    int m;

    if (x->ents[i].entry_type != LEDGER_ENTRY_TOOL_RESULT ||
        x->tokens[i] <= x->cfg.max_tool_tokens || !x->ents[i].text)
        return 0;
    len = strlen(x->ents[i].text);
    if (len <= 32)
        return 0;

    /* 截断目标按 token 预算换算成字节预算（用该条自身的 bytes/token 比例），
     * 并预留 48 字节给中间占位符。此前固定保留 80% 字节，会在“80% 字节仍
     * 超出 max_tool_tokens”时虚报节省量，使 L2/L3 误判已回到预算而跳过。
     * 若比例失真（调用方显式 token 数远大于文本可承载量），预算会小到无法
     * 容纳占位符；此时保留 32 字节正文 + 48 字节占位符的最小截断形态，
     * 仍会真实缩短文本，不放弃截断。 */
    uint64_t budget_bytes =
        ((uint64_t)len * (uint64_t)x->cfg.max_tool_tokens) / (uint64_t)x->tokens[i];
    if (budget_bytes >= len)
        return 0;
    if (budget_bytes < 80)
        budget_bytes = 80; /* 32 字节正文 + 48 字节占位符 */
    if (budget_bytes >= len)
        return 0;
    budget_bytes -= 48; /* 中间占位符预留 */

    head = utf8_snap_back(x->ents[i].text, (size_t)(budget_bytes / 2));
    tail_from = utf8_snap_fwd(x->ents[i].text, len,
                              len - (size_t)(budget_bytes - budget_bytes / 2));
    tail = len - tail_from;
    if (head + tail >= len)
        return 0;
    nlen = head + tail + 48;
    buf = AIRY_MALLOC(nlen);
    if (!buf)
        return 0;
    AIRY_MEMCPY(buf, x->ents[i].text, head);
    m = snprintf(buf + head, nlen - head, "\n…[truncated %zu tokens]…\n",
                 x->tokens[i] - x->cfg.max_tool_tokens);
    if (m <= 0 || (size_t)m >= nlen - head) {
        AIRY_FREE(buf);
        return 0;
    }
    AIRY_MEMCPY(buf + head + (size_t)m, x->ents[i].text + tail_from, tail);
    buf[head + (size_t)m + tail] = '\0';
    x->repl[i] = buf;
    x->act[i] = COMPRESS_ACTION_TRUNCATE;

    /* 按新文本实际字节数折算 token（向上取整，宁少报不多报）。 */
    size_t new_len = head + (size_t)m + tail;
    uint64_t new_tokens =
        ((uint64_t)x->tokens[i] * (uint64_t)new_len + (uint64_t)len - 1) / (uint64_t)len;
    if ((uint64_t)x->tokens[i] > new_tokens)
        x->saved += (size_t)((uint64_t)x->tokens[i] - new_tokens);
    return 1;
}

/* L1-3：精确去重（保留首条）。 */
static int l1_dedup(cmp_ctx_t *x, size_t i)
{
    uint64_t h;
    size_t j;

    if (!x->cfg.dedup || !x->ents[i].text)
        return 0;
    h = text_hash(x->ents[i].text);
    for (j = 0; j < i; j++) {
        if (x->act[j] != COMPRESS_ACTION_DROP && x->hashes[j] == h &&
            x->ents[j].text && strcmp(x->ents[j].text, x->ents[i].text) == 0) {
            if (x->act[i] != COMPRESS_ACTION_NONE)
                break;
            x->act[i] = COMPRESS_ACTION_DEDUP;
            x->saved += x->tokens[i];
            return 1;
        }
    }
    x->hashes[i] = h;
    return 0;
}

void cmp_l1(cmp_ctx_t *x)
{
    size_t i;

    for (i = 0; i < x->count; i++) {
        if (cmp_protected(x, i))
            continue;
        if (x->cfg.l1_enabled) {
            if (l1_drop_turn(x, i))
                continue;
            (void)l1_truncate(x, i);
            if (l1_dedup(x, i))
                continue;
        }
        if (x->act[i] == COMPRESS_ACTION_NONE && x->ents[i].text)
            x->hashes[i] = text_hash(x->ents[i].text);
    }
}

/* L2 逐条目抽取：仅历史 assistant/user，且须实际缩短。 */
static void l2_extract(cmp_ctx_t *x, size_t i, const wordfreq_t *wf)
{
    char *summ;
    size_t new_tok;

    if (x->act[i] != COMPRESS_ACTION_NONE)
        return;
    if (x->ents[i].entry_type != LEDGER_ENTRY_ASSISTANT &&
        x->ents[i].entry_type != LEDGER_ENTRY_USER)
        return;
    if ((int)i == x->cur_user)
        return;
    if (x->turn_of[i] == 1 && x->ents[i].entry_type == LEDGER_ENTRY_USER)
        return;
    if (x->tokens[i] < 32 || !x->ents[i].text)
        return;

    summ = extract_key_sentences(x->ents[i].text, wf);
    if (summ && strcmp(summ, x->ents[i].text) != 0 &&
        strlen(summ) < strlen(x->ents[i].text)) {
        new_tok = airy_token_counter_count(x->counter, summ);
        if (new_tok < x->tokens[i]) {
            x->repl[i] = summ;
            summ = NULL;
            x->act[i] = COMPRESS_ACTION_EXTRACT;
            x->saved += x->tokens[i] - new_tok;
        }
    }
    AIRY_FREE(summ);
}

/* L2：L1 后仍超预算则对历史轮次抽取关键句。
 * 生效须双条件：显式开启 且 A/B 门禁放行（fail-closed）。 */
void cmp_l2(cmp_ctx_t *x, mem_ledger_t *ledger, const char *session_id, size_t used)
{
    size_t budget = 0;
    size_t headroom = 0;
    size_t remaining;
    double warn_at;
    int over_budget;
    wordfreq_t wf;
    size_t i;

    if (x->cfg.l2_enabled && mem_compress_gate_pass(&x->cfg.gate)) {
        if (ledger)
            mem_ledger_budget(ledger, session_id, NULL, &budget, &headroom);
        remaining = used > x->saved ? used - x->saved : 0;
        warn_at = (double)budget * (ledger ? mem_ledger_warn_ratio(ledger) : 0.8);
        over_budget = budget > 0 && remaining >= (size_t)warn_at;
        if (over_budget || x->turns > (int)x->cfg.max_turns) {
            AIRY_MEMSET(&wf, 0, sizeof(wf));
            for (i = 0; i < x->count; i++) {
                if (x->ents[i].text)
                    airy_words_scan(x->ents[i].text, strlen(x->ents[i].text),
                                    wordfreq_visit, &wf);
            }
            for (i = 0; i < x->count; i++)
                l2_extract(x, i, &wf);
            wordfreq_free(&wf);
        }
    }
    /* turn_of 留给 L3 候选判定，统一在 cmp_l3 末尾释放 */
}

/* L3 候选：未被前置层处理、非保护、历史 user/assistant（首轮 user 除外）。 */
static int l3_candidate(const cmp_ctx_t *x, size_t i)
{
    if (x->act[i] != COMPRESS_ACTION_NONE || !x->ents[i].text)
        return 0;
    if (x->ents[i].entry_type != LEDGER_ENTRY_ASSISTANT &&
        x->ents[i].entry_type != LEDGER_ENTRY_USER)
        return 0;
    if ((int)i == x->cur_user)
        return 0;
    if (x->turn_of && x->turn_of[i] == 1 && x->ents[i].entry_type == LEDGER_ENTRY_USER)
        return 0; /* 首轮 user（任务目标）不折叠 */
    return 1;
}

/* L3：L1/L2 后仍超预算则对历史窗口整体调注入式摘要器（llm.complete 快
 * 模型）生成结构化摘要，以 compressed 块替换原始消息（14-prompt-compression
 * .md 方案 C）。生效须三条件：显式开启、门禁放行（与 L2 共用，fail-closed）、
 * 摘要器就位。摘要器失败或不省 token 时不产生动作（兜底层不阻断主路径）。
 * 首个候选 repl 为压缩块，其余折叠（SUMMARIZE + 空 repl，不进重组上下文，
 * 仍进 plans 供 ledger.mark 审计）。 */
void cmp_l3(cmp_ctx_t *x, mem_ledger_t *ledger, const char *session_id, size_t used)
{
    size_t budget = 0;
    size_t headroom = 0;
    size_t remaining;
    double warn_at;
    int over_budget;
    strvec_t join;
    char *blob = NULL;
    char *summary = NULL;
    size_t blob_len = 1;
    size_t cand_tokens = 0;
    size_t new_tok;
    size_t i;
    int first = -1;

    if (x->cfg.l3_enabled && x->cfg.summarize_fn && mem_compress_gate_pass(&x->cfg.gate)) {
        if (ledger)
            mem_ledger_budget(ledger, session_id, NULL, &budget, &headroom);
        remaining = used > x->saved ? used - x->saved : 0;
        warn_at = (double)budget * (ledger ? mem_ledger_warn_ratio(ledger) : 0.8);
        over_budget = budget > 0 && remaining >= (size_t)warn_at;
        if (over_budget || x->turns > (int)x->cfg.max_turns) {
            AIRY_MEMSET(&join, 0, sizeof(join));
            for (i = 0; i < x->count; i++) {
                if (!l3_candidate(x, i))
                    continue;
                if (first < 0)
                    first = (int)i;
                cand_tokens += x->tokens[i];
                blob_len += strlen(x->ents[i].text) + 2;
                strvec_push(&join, x->ents[i].text);
            }
            /* 至少两条候选才聚合摘要：单条历史消息留给 L2 逐条抽取 */
            if (join.count > 1) {
                blob = AIRY_MALLOC(blob_len);
                if (blob) {
                    blob[0] = '\0';
                    for (i = 0; i < join.count; i++) {
                        if (i)
                            strncat(blob, "\n\n", 2);
                        strncat(blob, join.items[i], strlen(join.items[i]));
                    }
                    summary = x->cfg.summarize_fn(blob, x->cfg.summarize_ud);
                    AIRY_FREE(blob);
                }
            }
            strvec_free(&join);
            if (summary && summary[0]) {
                new_tok = airy_token_counter_count(x->counter, summary);
                if (new_tok < cand_tokens) {
                    size_t plen = strlen(summary) + 16;
                    char *repl = AIRY_MALLOC(plen);
                    if (repl) {
                        snprintf(repl, plen, "[compressed] %s", summary);
                        x->repl[first] = repl;
                        x->act[first] = COMPRESS_ACTION_SUMMARIZE;
                        x->saved += cand_tokens - new_tok;
                        /* 其余候选折叠：进 plans 审计，不进重组上下文 */
                        for (i = (size_t)first + 1; i < x->count; i++) {
                            if (l3_candidate(x, i))
                                x->act[i] = COMPRESS_ACTION_SUMMARIZE;
                        }
                    }
                }
            }
            AIRY_FREE(summary);
        }
    }
    AIRY_FREE(x->turn_of);
    x->turn_of = NULL;
}
