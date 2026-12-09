// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_backoff.c
 * @brief DAG 重试退避位移封顶回归（0.1.21 §45.23 P1-15）。
 *
 * retry_count 可由外部 DAG 配置推高。旧实现按 retry_count-1 直接左移，
 * 计数超过 64 时触发未定义行为，退避时间退化为 0 或巨大值。本用例
 * 白盒调用 node_backoff，断言超大计数下位移被封顶、退避钳到 5 分钟。
 */

#include "../src/dag/sched_dag_engine.c"

#include "error.h"
#include "platform.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static sched_dag_node_t *make_node(uint32_t retry_count, uint32_t max_retries)
{
    sched_dag_node_t *node = (sched_dag_node_t *)calloc(1, sizeof(*node));
    assert(node != NULL);
    node->id = (char *)"n1";
    node->goal = (char *)"goal";
    node->retry_count = retry_count;
    /* retry_count+10 在接近 UINT32_MAX 时会回绕成小于 retry_count 的值，
     * 会使 node_backoff 的 "次数用尽" 早退误判，这里钳到上限。 */
    node->max_retries = (max_retries < retry_count) ? 0xFFFFFFFFu : max_retries;
    node->retry_delay_ms = 1;
    node->status = SCHED_DAG_NODE_RUNNING;
    return node;
}

static void expect_cap_backoff(uint32_t retry_count)
{
    sched_dag_t dag;
    memset(&dag, 0, sizeof(dag));
    dag.dag_id = (char *)"backoff";
    dag.created_at_ms = airy_time_wall_ms();
    dag.retry_budget_ms = 0;

    sched_dag_node_t *node = make_node(retry_count, retry_count + 10);
    uint64_t t0 = airy_time_wall_ms();
    int rc = node_backoff(&dag, node, AIRY_ERR_TIMEOUT);

    assert(rc == 1);
    assert(node->retry_count == retry_count + 1);
    assert(node->status == SCHED_DAG_NODE_PENDING);
    assert(node->retry_at_ms >= t0);

    uint64_t wait = node->retry_at_ms - t0;
    /* 位移封顶后 1ms<<20 仍超 5 分钟上限，最终退避必须等于 300000ms。 */
    assert(wait >= 299000 && wait <= 301000);

    AIRY_FREE(node->error);
    free(node);
}

int main(void)
{
    expect_cap_backoff(65);
    expect_cap_backoff(1000);
    expect_cap_backoff(0xFFFFFFFEu);

    /* 次数用尽后不再退避。 */
    sched_dag_t dag;
    memset(&dag, 0, sizeof(dag));
    dag.dag_id = (char *)"backoff";
    sched_dag_node_t *node = make_node(3, 3);
    assert(node_backoff(&dag, node, AIRY_ERR_TIMEOUT) == 0);
    assert(node->retry_count == 3);

    /* 永久错误不退避。 */
    node->max_retries = 10;
    assert(node_backoff(&dag, node, AIRY_ERR_PERMISSION_DENIED) == 0);
    assert(node->retry_count == 3);

    AIRY_FREE(node->error);
    free(node);

    printf("sched backoff shift cap: PASSED\n");
    return 0;
}
