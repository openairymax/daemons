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
 * 可经 ledger.history 回放。
 */

#include "compress.h"

#include "airy_memory.h"
#include "safe_utf8.h"
#include "token.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ─── 内部辅助 ─────────────────────────────────────────────────────────── */

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} strvec_t;

static void strvec_push(strvec_t *v, const char *s)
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

static void strvec_free(strvec_t *v)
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

typedef struct {
    char **words;
    int *freq;
    size_t count;
    size_t cap;
} wordfreq_t;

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

static void wordfreq_visit(void *ud, const char *word)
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

static void wordfreq_free(wordfreq_t *wf)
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
static char *extract_key_sentences(const char *text, const wordfreq_t *wf)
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
static uint64_t text_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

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

/* ─── 主流程 ───────────────────────────────────────────────────────────── */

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

static void cmp_l1(cmp_ctx_t *x)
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
static void cmp_l2(cmp_ctx_t *x, mem_ledger_t *ledger, const char *session_id, size_t used)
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
static void cmp_l3(cmp_ctx_t *x, mem_ledger_t *ledger, const char *session_id, size_t used)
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
