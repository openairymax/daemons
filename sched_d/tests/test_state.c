// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_state.c
 * @brief Adaptive scheduler EMA state survives service recreation.
 */

#include "service/sched_service_internal.h"
#include "error.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static sched_service_t *make_svc(void)
{
    sched_config_t cfg = {0};
    cfg.strategy = SCHED_STRATEGY_WEIGHTED;
    cfg.dag_max_parallel = 4;
    sched_service_t *svc = NULL;
    assert(sched_service_create(&cfg, &svc) == 0);
    return svc;
}

int main(void)
{
    const char *path = getenv("AIRY_SCHED_STATE_FILE");
    if (!path || !*path)
        path = "/tmp/sched_state_test.state";
    unlink(path);

    sched_service_t *svc = make_svc();
    agent_info_t a = {0};
    a.agent_id = "agent-persist";
    a.agent_name = "agent-persist";
    a.success_rate = 0.5f;
    a.weight = 1.0f;
    a.is_available = true;
    a.reports_stats = true;
    assert(sched_service_register_agent(svc, &a) == 0);
    assert(sched_feedback(svc, "agent-persist", true, 100) == 0);
    float stored_success = svc->agents[0]->success_rate;
    float stored_weight = svc->agents[0]->weight;
    assert(stored_success > 0.99f);
    sched_service_destroy(svc);

    svc = make_svc();
    agent_info_t restored = {0};
    restored.agent_id = "agent-persist";
    restored.agent_name = "agent-persist";
    restored.weight = 1.0f;
    restored.is_available = true;
    assert(sched_service_register_agent(svc, &restored) == 0);
    assert(svc->agents[0]->success_rate > 0.99f);
    assert(svc->agents[0]->avg_response_time_ms == 100);
    assert(svc->agents[0]->weight == stored_weight);
    sched_service_destroy(svc);

    unlink(path);
    printf("test_state: PASS\n");
    return 0;
}
