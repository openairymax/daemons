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

int rpc_gw_ok(const char *tok)
{
    size_t n;
    uint64_t ts = 0;
    uint64_t now;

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
    now = airy_time_wall_ms();
    if (ts > now + GW_TOK_SKEW_MS)
        return 0;
    return now - ts <= GW_TOK_TTL_MS;
}
