/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cache_sem.c
 * @brief 语义缓存 L1 相似度：token 集合构建与 Jaccard 加权打分。
 */

#include "cache_int.h"
#include "airy_memory.h"
#include "token.h"

#include <string.h>

typedef struct {
    char **tokens;
    size_t count;
    size_t cap;
} token_set_t;

typedef struct {
    token_set_t *set;
    int full;
} token_fill_t;

static int token_contains(const token_set_t *set, const char *tok)
{
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->tokens[i], tok) == 0)
            return 1;
    }
    return 0;
}

static void token_fill_visit(void *ud, const char *token)
{
    token_fill_t *f = (token_fill_t *)ud;
    token_set_t *s = f->set;
    if (f->full || token_contains(s, token))
        return;
    if (s->count == s->cap) {
        size_t ncap = s->cap * 2;
        char **nt = AIRY_REALLOC(s->tokens, sizeof(char *) * ncap);
        if (!nt) {
            f->full = 1;
            return;
        }
        s->tokens = nt;
        s->cap = ncap;
    }
    char *dup = AIRY_STRDUP(token);
    if (dup)
        s->tokens[s->count++] = dup;
}

static void token_set_build(const char *text, token_set_t *out)
{
    AIRY_MEMSET(out, 0, sizeof(*out));
    out->cap = 64;
    out->tokens = AIRY_MALLOC(sizeof(char *) * out->cap);
    token_fill_t f = {out, out->tokens == NULL};
    if (out->tokens)
        airy_words_scan(text, strlen(text), token_fill_visit, &f);
}

static void token_set_free(token_set_t *set)
{
    for (size_t i = 0; i < set->count; i++)
        AIRY_FREE(set->tokens[i]);
    AIRY_FREE(set->tokens);
    set->tokens = NULL;
    set->count = 0;
    set->cap = 0;
}

/* 得分 = 0.8*jaccard + 0.2*长度比；两者任一过低直接压低得分防误命中 */
double cache_sem_score(const char *a, const char *b)
{
    token_set_t sa, sb;
    size_t inter = 0, uni = 0;
    size_t la = strlen(a), lb = strlen(b);
    double jaccard, len_ratio;

    if (la == 0 || lb == 0)
        return 0.0;

    token_set_build(a, &sa);
    token_set_build(b, &sb);

    if (sa.count == 0 && sb.count == 0) {
        token_set_free(&sa);
        token_set_free(&sb);
        return 0.0;
    }
    if (sa.count == 0 || sb.count == 0) {
        token_set_free(&sa);
        token_set_free(&sb);
        return 0.0;
    }

    for (size_t i = 0; i < sa.count; i++) {
        if (token_contains(&sb, sa.tokens[i]))
            inter++;
    }
    uni = sa.count + sb.count - inter;
    jaccard = uni > 0 ? (double)inter / (double)uni : 0.0;
    len_ratio = sa.count < sb.count ? (double)sa.count / (double)sb.count
                                    : (double)sb.count / (double)sa.count;

    token_set_free(&sa);
    token_set_free(&sb);

    return 0.8 * jaccard + 0.2 * len_ratio;
}
