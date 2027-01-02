/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_rpc_auth.c
 * @brief daemon RPC 调用端点凭据的签发与校验（B4-12）。
 */

#include "daemon_rpc_auth.h"

#include "airy_secret.h"
#include "platform_sync.h"
#include "platform_time.h"

#include <stdio.h>
#include <string.h>

#define GW_TOK_PREFIX "gw"
#define GW_TOK_PREFIX_LEN 2
#define GW_TOK_SKEW_MS 5000ULL
#define GW_TOK_TTL_MS 120000ULL

static unsigned char g_key[AIRY_SECRET_KEY_LEN];
static airy_once_t g_key_once = AIRY_ONCE_INIT;

static void rpc_auth_init(void)
{
    airy_secret_key("AIRY_SVC_AUTH_KEY", "agentrt/state/rpc_auth.key", g_key);
}

char *rpc_gw_make(void)
{
    char payload[32];

    airy_call_once(&g_key_once, rpc_auth_init);
    snprintf(payload, sizeof(payload), GW_TOK_PREFIX "%llx",
             (unsigned long long)airy_time_wall_ms());
    return airy_tok_sign(g_key, payload);
}

/* 解析令牌 payload 段的 16 进制毫秒时间戳；非法字符或溢出返回 0。 */
static int gw_tok_ts(const char *digits, size_t n, uint64_t *out)
{
    uint64_t ts = 0;

    for (size_t i = 0; i < n; i++) {
        char c = digits[i];
        unsigned v;
        if (c >= '0' && c <= '9')
            v = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v = (unsigned)(c - 'a' + 10);
        else
            return 0;
        if (ts > (0xFFFFFFFFFFFFULL >> 4))
            return 0;
        ts = (ts << 4) | v;
    }
    *out = ts;
    return 1;
}

static int gw_tok_fresh(uint64_t ts)
{
    uint64_t now = airy_time_wall_ms();

    if (ts > now + GW_TOK_SKEW_MS)
        return 0;
    return now - ts <= GW_TOK_TTL_MS;
}

int rpc_gw_ok(const char *tok)
{
    size_t n;
    uint64_t ts = 0;

    if (!tok || strncmp(tok, GW_TOK_PREFIX, GW_TOK_PREFIX_LEN) != 0)
        return 0;
    n = strlen(tok);
    if (n <= GW_TOK_PREFIX_LEN + AIRY_TOK_MAC_B64)
        return 0;
    airy_call_once(&g_key_once, rpc_auth_init);
    if (airy_tok_verify(g_key, tok) != 0)
        return 0;
    if (!gw_tok_ts(tok + GW_TOK_PREFIX_LEN, n - GW_TOK_PREFIX_LEN - AIRY_TOK_MAC_B64, &ts))
        return 0;
    return gw_tok_fresh(ts);
}

#define GW_CAP_SEP '|'
#define GW_CAP_MAX 48

static int gw_cap_valid(const char *cap)
{
    size_t n = cap ? strlen(cap) : 0;

    if (n == 0 || n > GW_CAP_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)cap[i];
        if (c <= 0x20 || c > 0x7e || c == GW_CAP_SEP)
            return 0;
    }
    return 1;
}

char *rpc_gw_make_cap(const char *cap)
{
    char payload[96];

    if (!gw_cap_valid(cap))
        return NULL;
    airy_call_once(&g_key_once, rpc_auth_init);
    snprintf(payload, sizeof(payload), GW_TOK_PREFIX "%llx" "%c" "%s",
             (unsigned long long)airy_time_wall_ms(), GW_CAP_SEP, cap);
    return airy_tok_sign(g_key, payload);
}

int rpc_gw_cap_ok(const char *tok, const char *cap)
{
    size_t n;
    size_t payload_len;
    const char *sep;
    const char *end;
    size_t cap_len;
    uint64_t ts = 0;

    if (!gw_cap_valid(cap) || !tok || strncmp(tok, GW_TOK_PREFIX, GW_TOK_PREFIX_LEN) != 0)
        return 0;
    n = strlen(tok);
    if (n <= GW_TOK_PREFIX_LEN + AIRY_TOK_MAC_B64)
        return 0;
    payload_len = n - AIRY_TOK_MAC_B64;
    sep = memchr(tok + GW_TOK_PREFIX_LEN, GW_CAP_SEP, payload_len - GW_TOK_PREFIX_LEN);
    if (!sep || sep == tok + GW_TOK_PREFIX_LEN)
        return 0;
    airy_call_once(&g_key_once, rpc_auth_init);
    if (airy_tok_verify(g_key, tok) != 0)
        return 0;
    if (!gw_tok_ts(tok + GW_TOK_PREFIX_LEN,
                   (size_t)(sep - (tok + GW_TOK_PREFIX_LEN)), &ts))
        return 0;
    if (!gw_tok_fresh(ts))
        return 0;
    end = memchr(sep + 1, GW_CAP_SEP, payload_len - (size_t)(sep - tok) - 1);
    cap_len = (size_t)((end ? end : tok + payload_len) - (sep + 1));
    return cap_len == strlen(cap) && memcmp(sep + 1, cap, cap_len) == 0;
}

int rpc_gw_tok_ok(const char *tok)
{
    size_t n;
    size_t payload_len;
    const char *sep;
    uint64_t ts = 0;

    if (!tok || strncmp(tok, GW_TOK_PREFIX, GW_TOK_PREFIX_LEN) != 0)
        return 0;
    n = strlen(tok);
    if (n <= GW_TOK_PREFIX_LEN + AIRY_TOK_MAC_B64)
        return 0;
    payload_len = n - AIRY_TOK_MAC_B64;
    sep = memchr(tok + GW_TOK_PREFIX_LEN, GW_CAP_SEP, payload_len - GW_TOK_PREFIX_LEN);
    if (!sep || sep == tok + GW_TOK_PREFIX_LEN)
        return 0;
    if (!gw_tok_ts(tok + GW_TOK_PREFIX_LEN,
                   (size_t)(sep - (tok + GW_TOK_PREFIX_LEN)), &ts))
        return 0;
    airy_call_once(&g_key_once, rpc_auth_init);
    if (airy_tok_verify(g_key, tok) != 0)
        return 0;
    return gw_tok_fresh(ts);
}

#define GW_WHO_MAX 48

static int gw_who_valid(const char *who, size_t n)
{
    if (n == 0 || n > GW_WHO_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)who[i];
        if (c <= 0x20 || c > 0x7e || c == GW_CAP_SEP)
            return 0;
    }
    return 1;
}

char *rpc_gw_make_who(const char *who, const char *cap)
{
    char payload[160];

    if (!gw_cap_valid(cap) || !gw_who_valid(who, who ? strlen(who) : 0))
        return NULL;
    airy_call_once(&g_key_once, rpc_auth_init);
    snprintf(payload, sizeof(payload), GW_TOK_PREFIX "%llx" "%c" "%s" "%c" "%s",
             (unsigned long long)airy_time_wall_ms(), GW_CAP_SEP, cap, GW_CAP_SEP, who);
    return airy_tok_sign(g_key, payload);
}

const char *rpc_gw_who(const char *tok)
{
    size_t n;
    size_t payload_len;
    const char *sep;
    const char *who;
    size_t who_len;

    if (!rpc_gw_tok_ok(tok))
        return NULL;
    n = strlen(tok);
    payload_len = n - AIRY_TOK_MAC_B64;
    sep = memchr(tok + GW_TOK_PREFIX_LEN, GW_CAP_SEP, payload_len - GW_TOK_PREFIX_LEN);
    if (!sep)
        return NULL;
    who = memchr(sep + 1, GW_CAP_SEP, payload_len - (size_t)(sep - tok) - 1);
    if (!who)
        return NULL;
    who++;
    who_len = payload_len - (size_t)(who - tok);
    if (!gw_who_valid(who, who_len))
        return NULL;
    return who;
}
