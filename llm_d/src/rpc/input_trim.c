// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file input_trim.c
 * @brief llm_d 输入侧上下文裁剪实现。
 */

#include "input_trim.h"

#include "airy_memory.h"

#include <stdlib.h>
#include <string.h>

/* 单条消息的协议开销（role/分隔符等）按 4 token 估。 */
#define LLM_TRIM_MSG_OVERHEAD 4u
/* 为模板差异与 tokenizer 估算误差预留的固定余量。 */
#define LLM_TRIM_SAFETY_TOKENS 256u
/* 未显式配置时的输出预留：模型 max_output 未解析前保守取 1024。 */
#define LLM_TRIM_RESERVE_DEFAULT 1024u
#define LLM_TRIM_KEEP_ROUNDS_DEFAULT 6u
#define LLM_TRIM_KEEP_ROUNDS_MAX 1000u

/* 与环境变量同口径的整数解析：非法值一律回落缺省，不把“解析失败”当 0。 */
static int env_positive_int(const char *name, int fallback)
{
    const char *raw = getenv(name);
    if (!raw || !raw[0])
        return fallback;
    char *end = NULL;
    long v = strtol(raw, &end, 10);
    if (!end || *end != '\0' || v <= 0 || v > 100000000L)
        return fallback;
    return (int)v;
}

/* 保守估算：ASCII 按 4 字节/token，非 ASCII 码点按 1 token/字。
 * 纯按字节 /4 会把中文（3 字节/字）低估到 0.75 token/字，预算因此
 * 系统性偏小，超窗请求仍被原样送给上游。 */
static uint32_t text_tokens(const char *s)
{
    uint32_t ascii = 0;
    uint32_t wide = 0;
    if (!s)
        return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x80)
            ascii++;
        else if ((*p & 0xC0) != 0x80) /* UTF-8 首字节计一个码点 */
            wide++;
    }
    return ascii / 4u + wide;
}

static uint32_t msg_tokens(const llm_message_t *m)
{
    uint32_t tokens = 0;
    if (!m)
        return 0;
    tokens += text_tokens(m->role);
    tokens += text_tokens(m->content);
    tokens += text_tokens(m->reasoning_content);
    tokens += text_tokens(m->tool_calls_json);
    return tokens + LLM_TRIM_MSG_OVERHEAD;
}

uint32_t llm_budget_tokens(const llm_request_config_t *cfg, uint32_t provider_window)
{
    int explicit_budget = env_positive_int("AIRY_LLM_INPUT_BUDGET_TOKENS", 0);
    if (explicit_budget > 0)
        return (uint32_t)explicit_budget;

    uint32_t window = 0;
    if (cfg && cfg->num_ctx > 0)
        window = cfg->num_ctx;
    else
        window = provider_window;
    if (window == 0)
        return 0; /* 窗口未知：不裁剪，避免凭空造上限 */

    uint32_t reserve = (cfg && cfg->max_tokens > 0) ? (uint32_t)cfg->max_tokens
                                                    : LLM_TRIM_RESERVE_DEFAULT;
    if (window <= reserve + LLM_TRIM_SAFETY_TOKENS) {
        /* 窗口极小（或请求输出预算几乎占满）：至少给输入一半，避免预算
         * 归零后完全失效，同时不把输出空间压成 0。 */
        uint32_t half = window / 2u;
        return half > 0 ? half : window;
    }
    return window - reserve - LLM_TRIM_SAFETY_TOKENS;
}

size_t llm_keep_messages(void)
{
    int rounds = env_positive_int("AIRY_LLM_INPUT_KEEP_ROUNDS", (int)LLM_TRIM_KEEP_ROUNDS_DEFAULT);
    if (rounds > (int)LLM_TRIM_KEEP_ROUNDS_MAX)
        rounds = (int)LLM_TRIM_KEEP_ROUNDS_MAX;
    return (size_t)rounds * 2u;
}

static int role_is(const llm_message_t *m, const char *role)
{
    return m && m->role && strcmp(m->role, role) == 0;
}

static int has_tool_calls(const llm_message_t *m)
{
    return m && m->tool_calls_json && m->tool_calls_json[0];
}

/* 前缀 system 是行为契约（角色、工具、约束），任何情况下都保留。 */
static size_t system_prefix_len(const llm_message_t *msgs, size_t count)
{
    size_t sys = 0;
    while (sys < count && role_is(&msgs[sys], "system"))
        sys++;
    return sys;
}

static uint32_t tokens_range(const llm_message_t *msgs, size_t from, size_t to)
{
    uint32_t sum = 0;
    for (size_t i = from; i < to; ++i)
        sum += msg_tokens(&msgs[i]);
    return sum;
}

/* 从尾部向前累计，遇到“已保留满 min_keep 且再加一条即超预算”时停下。 */
static size_t tail_keep_start(const llm_message_t *msgs, size_t count, size_t sys,
                              uint32_t budget_tokens, uint32_t cost, size_t min_keep)
{
    size_t start = count;
    while (start > sys) {
        uint32_t t = msg_tokens(&msgs[start - 1]);
        /* 尾部最少保留量优先于预算：宁可略超预算也要保住最新轮次。 */
        if ((count - start) >= min_keep && cost + t > budget_tokens)
            break;
        cost += t;
        --start;
    }
    if (start >= count)
        start = count - 1; /* 预算连最后一条都放不下：至少留一条 */
    return start;
}

/* 对齐完整轮次：不以 tool 结果或带 tool_calls 的 assistant 开头，
 * 否则上游会因“tool 消息没有对应的 call”直接 400。起点是 assistant
 * 且前一条是 user 时一并保留，避免“答无所问”。 */
static size_t align_round_start(const llm_message_t *msgs, size_t start, size_t sys)
{
    while (start > sys) {
        const llm_message_t *m = &msgs[start];
        if (role_is(m, "tool") || (role_is(m, "assistant") && has_tool_calls(m)))
            --start;
        else
            break;
    }
    if (start > sys && role_is(&msgs[start], "assistant") && role_is(&msgs[start - 1], "user"))
        --start;
    return start;
}

size_t llm_trim_messages(llm_message_t *msgs, size_t count, uint32_t budget_tokens,
                         size_t min_keep_messages, llm_msg_release_fn release)
{
    if (!msgs || count == 0 || budget_tokens == 0)
        return 0;

    size_t sys = system_prefix_len(msgs, count);
    if (sys == count)
        return 0;

    if (tokens_range(msgs, 0, count) <= budget_tokens)
        return 0; /* 未超预算：字节级不改动 */

    uint32_t cost = tokens_range(msgs, 0, sys);
    size_t min_keep = min_keep_messages ? min_keep_messages : 1u;
    if (min_keep > count - sys)
        min_keep = count - sys;

    size_t start = tail_keep_start(msgs, count, sys, budget_tokens, cost, min_keep);
    start = align_round_start(msgs, start, sys);

    if (start <= sys)
        return 0; /* 只可能丢 system 时不做裁剪：system 是行为契约 */

    /* 丢弃区间是 [sys, start)——前缀 system 始终原地保留，尾部消息前移
     * 到 system 之后，最后清零空槽，保证上层析构不会重复释放。 */
    for (size_t i = sys; i < start; ++i) {
        if (release)
            release(&msgs[i]);
        AIRY_MEMSET(&msgs[i], 0, sizeof(msgs[i]));
    }

    size_t kept = count - start;
    /* 源区间 [start, count) 与目标区间 [sys, sys+kept) 在 sys<start 时重叠，
     * 必须走 memmove 语义。macOS libSystem 的 memcpy 会检测重叠区间并
     * 直接终止进程（Linux glibc 静默按正向复制，故旧实现在 CI 只在 macOS 红）。 */
    AIRY_MEMMOVE(msgs + sys, msgs + start, kept * sizeof(*msgs));
    AIRY_MEMSET(msgs + sys + kept, 0, (start - sys) * sizeof(*msgs));
    return start - sys;
}
