// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_approval.c
 * @brief B5-04 审批等待取消与析构安全：等待者引用计数、取消/析构唤醒。
 */

#include "approval/tool_interactive_approval.h"
#include "airy_memory.h"
#include "platform_misc.h"
#include "platform_time.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
int main(void)
{
    return 0;
}
#else
#include "sync.h"

#include <pthread.h>
#include <unistd.h>

typedef struct {
    interactive_approval_t *mgr;
    airy_approval_outcome_t outcome;
    char *req;
} waiter_t;

static void *wait_thread(void *arg)
{
    waiter_t *w = (waiter_t *)arg;
    w->req = interactive_approval_block(w->mgr, "shell_run", "a", "{}", &w->outcome);
    return NULL;
}

static void wait_pending(interactive_approval_t *mgr)
{
    for (int i = 0; i < 2000; ++i) {
        char *json = interactive_approval_pending_list_json(mgr);
        int has = json && strstr(json, "request_id");
        if (json)
            AIRY_FREE(json);
        if (has)
            return;
        usleep(1000);
    }
    assert(0 && "pending request never appeared");
}

static void test_cancel(void)
{
    setenv("AIRY_TOOL_APPROVAL_MODE", "interactive", 1);
    interactive_approval_t *mgr = interactive_approval_create();
    assert(mgr);
    waiter_t w = {.mgr = mgr, .outcome = AIRY_APPROVAL_DENIED, .req = NULL};
    pthread_t th;
    assert(pthread_create(&th, NULL, wait_thread, &w) == 0);
    wait_pending(mgr);
    uint64_t t0 = airy_time_ms();
    assert(interactive_approval_cancel_all(mgr) == 0);
    pthread_join(th, NULL);
    assert(airy_time_ms() - t0 < 1000);
    assert(w.outcome == AIRY_APPROVAL_DENIED);
    AIRY_FREE(w.req);
    interactive_approval_destroy(mgr);
}

static void test_destroy_waiting(void)
{
    setenv("AIRY_TOOL_APPROVAL_MODE", "interactive", 1);
    interactive_approval_t *mgr = interactive_approval_create();
    assert(mgr);
    waiter_t w = {.mgr = mgr, .outcome = AIRY_APPROVAL_ALLOWED, .req = NULL};
    pthread_t th;
    assert(pthread_create(&th, NULL, wait_thread, &w) == 0);
    wait_pending(mgr);
    uint64_t t0 = airy_time_ms();
    interactive_approval_destroy(mgr);
    assert(airy_time_ms() - t0 < 1000);
    pthread_join(th, NULL);
    assert(w.outcome == AIRY_APPROVAL_DENIED);
    AIRY_FREE(w.req);
}

int main(void)
{
    test_cancel();
    test_destroy_waiting();
    puts("test_approval PASS");
    return 0;
}
#endif /* !_WIN32 */
