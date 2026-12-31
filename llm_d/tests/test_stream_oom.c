// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_stream_oom.c
 * @brief B6-13：流式累积缓冲处于 OOM 残留态时禁止写 NULL。
 *
 * 模拟分配失败后 acc_content=NULL 而 acc_cap 仍为 4096 的现场，
 * 断言推送入口识别错误态、返回 OMEM 且不触发空指针写。
 */

#include "airy_memory.h"
#include "airy_prov/toolstream.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_stale_capacity_marks_oom(void)
{
    provider_stream_acc_t acc;
    provider_stream_acc_init(&acc, NULL, NULL);
    assert(acc.acc_content != NULL && acc.acc_cap == 4096);

    AIRY_FREE(acc.acc_content);
    acc.acc_content = NULL;
    acc.acc_cap = 4096;
    acc.acc_len = 0;

    int rc = provider_stream_text_push(&acc, "payload");
    assert(rc != 0);
    assert(acc.oom == 1);
    assert(acc.acc_content == NULL);
    assert(acc.acc_len == 0);
    provider_stream_acc_free(&acc);
}

static void test_init_oom_state_short_circuits(void)
{
    provider_stream_acc_t acc;
    memset(&acc, 0, sizeof(acc));
    acc.oom = 1;

    int rc = provider_stream_text_push(&acc, "payload");
    assert(rc != 0);
    assert(acc.acc_content == NULL);
    provider_stream_acc_free(&acc);
}

int main(void)
{
    printf("=== B6-13 provider stream OOM safety ===\n");
    test_stale_capacity_marks_oom();
    test_init_oom_state_short_circuits();
    printf("PASSED\n");
    return 0;
}
