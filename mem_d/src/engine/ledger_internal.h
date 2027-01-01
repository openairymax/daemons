/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file ledger_internal.h
 * @brief 上下文台账跨翻译单元内部结构：条目/会话/台账状态与共享定位函数。
 */

#ifndef MEM_D_LEDGER_INTERNAL_H
#define MEM_D_LEDGER_INTERNAL_H

#include "ledger.h"
#include "token.h"

#include <stddef.h>
#include <stdint.h>

#define LEDGER_ENTRY_ID_HEX 32
#define LEDGER_FAMILY_NAME_MAX 16
#define MAX_SESSION_ID_LEN 255

typedef struct ledger_entry {
    uint64_t seq;
    char entry_id[LEDGER_ENTRY_ID_HEX + 1];
    char *session_id;
    int entry_type;
    size_t token_in;
    size_t token_out;
    char *source;
    int status;
    uint64_t created_at;
    char *ref_id;
    char supersedes[LEDGER_ENTRY_ID_HEX + 1];
    struct ledger_entry *next;
} ledger_entry_t;

typedef struct ledger_session {
    char *session_id;
    ledger_entry_t *head;   /* append-only 链（旧 → 新） */
    ledger_entry_t *tail;
    size_t entry_count;
    size_t active_tokens;   /* active 条目 token_in 合计（预算依据） */
    size_t budget;
    struct ledger_session *next;
} ledger_session_t;

struct mem_ledger {
    ledger_session_t *sessions;
    size_t session_count;
    size_t entry_count;
    size_t total_tokens;
    size_t default_budget;
    double warn_ratio;
    size_t max_sessions;
    size_t max_entries;
    airy_token_counter_t *counter;
    char token_family[LEDGER_FAMILY_NAME_MAX];   /* 声明注入的计数分词族（B5） */
    unsigned long seq;
};

void entry_id_gen(mem_ledger_t *ledger, char out[LEDGER_ENTRY_ID_HEX + 1]);
ledger_session_t *session_find(mem_ledger_t *ledger, const char *session_id);

#endif /* MEM_D_LEDGER_INTERNAL_H */
