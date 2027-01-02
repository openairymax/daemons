// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_rpc_auth.c
 * @brief B4-12 tool_d RPC 调用端点身份：external 仅认可 gateway 签名凭据。
 */

#include "tool_d_internal.h"

#include "airy_memory.h"
#include "airy_secret.h"
#include "daemon_rpc_auth.h"
#include "platform_time.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static cJSON *mk_params(const char *tok)
{
    cJSON *p = cJSON_CreateObject();
    assert(p);
    if (tok)
        cJSON_AddStringToObject(p, "_gw_tok", tok);
    return p;
}

static void test_forged_external(void)
{
    cJSON *p = mk_params(NULL);

    assert(toolrpc_gw_ok(p) == 0);
    assert(strcmp(toolrpc_subject(p, "external"), "anonymous") == 0);
    cJSON_Delete(p);
}

static void test_signed_gateway(void)
{
    char *tok = rpc_gw_make();
    assert(tok);
    cJSON *p = mk_params(tok);
    assert(toolrpc_gw_ok(p) == 1);
    assert(strcmp(toolrpc_subject(p, "external"), "external") == 0);
    cJSON_Delete(p);
    AIRY_FREE(tok);
}

static void test_named_subject_unchanged(void)
{
    cJSON *p = mk_params(NULL);

    assert(strcmp(toolrpc_subject(p, "coding_v1"), "coding_v1") == 0);
    assert(strcmp(toolrpc_subject(p, "tool_d"), "anonymous") == 0);
    assert(strcmp(toolrpc_subject(p, NULL), "anonymous") == 0);
    assert(strcmp(toolrpc_subject(p, ""), "anonymous") == 0);
    cJSON_Delete(p);
}

static void test_tamper_and_wrong_key(void)
{
    char *tok = rpc_gw_make();
    assert(tok);
    assert(strlen(tok) > 8);
    char *bad = AIRY_STRDUP(tok);
    assert(bad);
    bad[4] = (bad[4] == '0') ? '1' : '0';
    assert(rpc_gw_ok(bad) == 0);
    AIRY_FREE(bad);

    unsigned char other[AIRY_SECRET_KEY_LEN];
    memset(other, 0x5a, sizeof(other));
    char payload[32];
    snprintf(payload, sizeof(payload), "gw%llx", (unsigned long long)airy_time_wall_ms());
    char *forged = airy_tok_sign(other, payload);
    assert(forged);
    assert(rpc_gw_ok(forged) == 0);
    AIRY_FREE(forged);
    AIRY_FREE(tok);
}

static void test_missing_prefix_stale_future(void)
{
    unsigned char key[AIRY_SECRET_KEY_LEN];
    char payload[32];
    char *tok;

    airy_secret_key("AIRY_SVC_AUTH_KEY", "agentrt/state/rpc_auth.key", key);

    snprintf(payload, sizeof(payload), "xx%llx",
             (unsigned long long)airy_time_wall_ms());
    tok = airy_tok_sign(key, payload);
    assert(tok && rpc_gw_ok(tok) == 0);
    AIRY_FREE(tok);

    tok = airy_tok_sign(key, "gw0");
    assert(tok && rpc_gw_ok(tok) == 0);
    AIRY_FREE(tok);

    snprintf(payload, sizeof(payload), "gw%llx",
             (unsigned long long)(airy_time_wall_ms() + 3600000ULL));
    tok = airy_tok_sign(key, payload);
    assert(tok && rpc_gw_ok(tok) == 0);
    AIRY_FREE(tok);
}

int main(void)
{
    test_forged_external();
    test_signed_gateway();
    test_named_subject_unchanged();
    test_tamper_and_wrong_key();
    test_missing_prefix_stale_future();
    printf("test_rpc_auth PASS\n");
    return 0;
}
