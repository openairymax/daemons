/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file compress_text.c
 * @brief 提示词压缩文本域：句子切分、词频统计、关键句抽取与文本哈希。
 */

#include "compress_internal.h"

#include "airy_memory.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>


void strvec_push(strvec_t *v, const char *s)
{
    if (v->count == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 8;
        char **ni = AIRY_REALLOC(v->items, sizeof(char *) * ncap);
        if (!ni)
            return;
        v->items = ni;
        v->cap = ncap;
    }
    char *d = AIRY_STRDUP(s);
    if (d)
        v->items[v->count++] = d;
}

void strvec_free(strvec_t *v)
{
    for (size_t i = 0; i < v->count; i++)
        AIRY_FREE(v->items[i]);
    AIRY_FREE(v->items);
    AIRY_MEMSET(v, 0, sizeof(*v));
}

/* UTF-8 字节序列前缀匹配（避免 CJK 标点多字符常量告警 + 误匹配） */
static int starts_with_utf8(const unsigned char *p, const char *seq)
{
    for (int i = 0; seq[i]; i++) {
        if (p[i] != (unsigned char)seq[i])
            return 0;
    }
    return 1;
}

/* 句子切分：按 。！？!?；; . 或换行切分 */
static void split_sentences(const char *text, strvec_t *out)
{
    const unsigned char *start = (const unsigned char *)text;
    for (const unsigned char *p = (const unsigned char *)text;; p++) {
        /* CJK 标点：。=E3 80 82，！=EF BC 81，？=EF BC 9F，；=EF BC 9B */
        int is_sep = *p == '\0' || *p == '!' || *p == '?' || *p == ';' || *p == '.' ||
                     *p == '\n' || starts_with_utf8(p, "\xE3\x80\x82") ||
                     starts_with_utf8(p, "\xEF\xBC\x81") || starts_with_utf8(p, "\xEF\xBC\x9F") ||
                     starts_with_utf8(p, "\xEF\xBC\x9B");
        if (is_sep) {
            if (p > start) {
                size_t len = (size_t)(p - start);
                char *buf = AIRY_MALLOC(len + 1);
                if (buf) {
                    AIRY_MEMCPY(buf, start, len);
                    buf[len] = '\0';
                    int blank = 1;
                    for (char *q = buf; *q; q++) {
                        if (*q != ' ' && *q != '\t' && *q != '\r') {
                            blank = 0;
                            break;
                        }
                    }
                    if (!blank)
                        strvec_push(out, buf);
                    AIRY_FREE(buf);
                }
            }
            if (*p == '\0')
                break;
            start = p + 1;
        }
    }
}

/* 指令动词集合 */
static int is_instruction_word(const char *w)
{
    static const char *const words[] = {"please", "ensure",  "must",  "always", "never",
                                        "verify", "confirm", "注意", "确保",   "需要",
                                        "必须",   "请",      "务必", "不要"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strcmp(w, words[i]) == 0)
            return 1;
    }
    return 0;
}


static void wordfreq_add(wordfreq_t *wf, const char *word)
{
    for (size_t i = 0; i < wf->count; i++) {
        if (strcmp(wf->words[i], word) == 0) {
            wf->freq[i]++;
            return;
        }
    }
    if (wf->count == wf->cap) {
        size_t ncap = wf->cap ? wf->cap * 2 : 32;
        char **nw = AIRY_REALLOC(wf->words, sizeof(char *) * ncap);
        int *nf = AIRY_REALLOC(wf->freq, sizeof(int) * ncap);
        if (!nw || !nf) {
            AIRY_FREE(nw);
            AIRY_FREE(nf);
            return;
        }
        wf->words = nw;
        wf->freq = nf;
        wf->cap = ncap;
    }
    wf->words[wf->count] = AIRY_STRDUP(word);
    if (wf->words[wf->count])
        wf->freq[wf->count++] = 1;
}

void wordfreq_visit(void *ud, const char *word)
{
    wordfreq_add((wordfreq_t *)ud, word);
}

static int wordfreq_get(const wordfreq_t *wf, const char *word)
{
    for (size_t i = 0; i < wf->count; i++) {
        if (strcmp(wf->words[i], word) == 0)
            return wf->freq[i];
    }
    return 0;
}

void wordfreq_free(wordfreq_t *wf)
{
    for (size_t i = 0; i < wf->count; i++)
        AIRY_FREE(wf->words[i]);
    AIRY_FREE(wf->words);
    AIRY_FREE(wf->freq);
    AIRY_MEMSET(wf, 0, sizeof(*wf));
}

/* 单词权重：高频术语 +0.1，指令动词 +0.5（同词可叠加）。 */
static double word_weight(const char *w, const wordfreq_t *wf)
{
    double s = 0.0;

    if (wordfreq_get(wf, w) > 1)
        s += 0.1;
    if (is_instruction_word(w))
        s += 0.5;
    return s;
}

/* 单句得分：仅 ASCII 字母数字成词，大写折叠小写。 */
static double sent_score(const char *text, const wordfreq_t *wf)
{
    const unsigned char *p = (const unsigned char *)text;
    char word[128];
    double s = 0.0;
    size_t wlen = 0;

    for (;; p++) {
        unsigned char c = *p;
        int alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    (c >= 'A' && c <= 'Z');
        if (alnum && wlen < sizeof(word) - 1)
            word[wlen++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        else if (!alnum && wlen) {
            word[wlen] = '\0';
            s += word_weight(word, wf);
            wlen = 0;
        }
        if (!c)
            break;
    }
    return s;
}

/* 摘要句数 K：n/2 钳制在 [2,3]。 */
static size_t top_k(size_t n)
{
    size_t k = n / 2;

    return k < 2 ? 2 : (k > 3 ? 3 : k);
}

/* 未选中句中的最高分下标；已全部选中返回 n。 */
static size_t top_rest(const double *scores, const int *picked, size_t n)
{
    size_t best = n;

    for (size_t i = 0; i < n; i++) {
        if (picked[i])
            continue;
        if (best == n || scores[i] > scores[best])
            best = i;
    }
    return best;
}

/* 抽取关键句：位置加权 + 高频术语 + 指令动词，取 top K 句 */
char *extract_key_sentences(const char *text, const wordfreq_t *wf)
{
    strvec_t sents;
    size_t total = 0;
    char *out;
    size_t k;

    AIRY_MEMSET(&sents, 0, sizeof(sents));
    split_sentences(text, &sents);
    if (sents.count <= 2) {
        strvec_free(&sents);
        return AIRY_STRDUP(text);
    }

    size_t n = sents.count;
    double *scores = AIRY_CALLOC(n, sizeof(double));
    int *picked = AIRY_CALLOC(n, sizeof(int));
    if (!scores || !picked) {
        AIRY_FREE(scores);
        AIRY_FREE(picked);
        strvec_free(&sents);
        return AIRY_STRDUP(text);
    }

    /* 位置加权：首句主题 +0.3，末句结论 +0.2。 */
    for (size_t i = 0; i < n; i++)
        scores[i] = sent_score(sents.items[i], wf) + (i == 0 ? 0.3 : 0.0) +
                    (i + 1 == n ? 0.2 : 0.0);

    k = top_k(n);
    for (size_t t = 0; t < k; t++) {
        size_t best = top_rest(scores, picked, n);
        if (best != n)
            picked[best] = 1;
    }

    /* 摘要总长 = 选中句长 + 每句一个换行。 */
    for (size_t i = 0; i < n; i++)
        if (picked[i])
            total += strlen(sents.items[i]) + 1;
    out = AIRY_MALLOC(total + 1);
    if (out) {
        out[0] = '\0';
        for (size_t i = 0; i < n; i++) {
            if (!picked[i])
                continue;
            strncat(out, sents.items[i], strlen(sents.items[i]));
            strncat(out, "\n", 1);
        }
    }

    AIRY_FREE(scores);
    AIRY_FREE(picked);
    strvec_free(&sents);
    return out ? out : AIRY_STRDUP(text);
}

/* 简单 FNV-1a 文本哈希（去重用） */
uint64_t text_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}
