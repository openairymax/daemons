/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file compress_internal.h
 * @brief 提示词压缩跨翻译单元内部结构：上下文句柄、句法/词频辅助与分层阶段入口。
 */

#ifndef MEM_D_COMPRESS_INTERNAL_H
#define MEM_D_COMPRESS_INTERNAL_H

#include "compress.h"
#include "token.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} strvec_t;

typedef struct {
    char **words;
    int *freq;
    size_t count;
    size_t cap;
} wordfreq_t;

/* 压缩上下文：条目窗口 + 派生缓冲 + 累计状态，供各阶段处理器共享。 */
typedef struct {
    const compress_entry_in_t *ents;
    size_t count;
    compress_config_t cfg;
    airy_token_counter_t *counter;
    int *act;
    char **repl;
    uint64_t *hashes;
    size_t *tokens;
    compress_plan_item_t *plans;
    size_t nplans;
    size_t saved;
    int *turn_of;
    int turns;
    int cur_user;
} cmp_ctx_t;

void strvec_push(strvec_t *v, const char *s);
void strvec_free(strvec_t *v);
char *extract_key_sentences(const char *text, const wordfreq_t *wf);
uint64_t text_hash(const char *s);
void wordfreq_visit(void *ud, const char *word);
void wordfreq_free(wordfreq_t *wf);

void cmp_l1(cmp_ctx_t *x);
void cmp_l2(cmp_ctx_t *x, mem_ledger_t *ledger, const char *session_id, size_t used);
void cmp_l3(cmp_ctx_t *x, mem_ledger_t *ledger, const char *session_id, size_t used);

#endif /* MEM_D_COMPRESS_INTERNAL_H */
