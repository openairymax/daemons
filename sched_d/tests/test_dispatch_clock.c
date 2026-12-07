/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file test_dispatch_clock.c
 * @brief P1-14 回归：派发预算只认单调时钟，墙钟跳变不得改变剩余预算。
 * @details 链接器 --wrap 把 airy_time_wall_ms 替换为可控值，模拟 NTP 回拨
 *          （墙钟归零）与手动前跳（墙钟到 UINT64_MAX）。修复前 disp_left
 *          用墙钟计算 used，回拨会下溢成极大值、前跳会让 used 直接超预算，
 *          两者都使 sched_disp_left() 返回 0（提前放弃派发）；修复后只看
 *          airy_time_ms，墙钟任意跳变都不影响结果。
 */

#include "sched_daemon_internal.h"
#include "platform_time.h"
#include "platform_misc.h"

#include <stdint.h>
#include <stdio.h>
#include <time.h>

static uint64_t g_wall_ms;

/* GNU ld 用 --wrap 重定向调用；Apple ld 不支持 --wrap，改为在本 TU 直接
 * 提供同名强符号，静态库成员因符号已满足而不会被拉入。两个平台注入的
 * 都是同一个可控墙钟，断言面完全一致。
 *
 * --wrap 要求的符号名固定为 __wrap_<原名>（24 字节），超出函数名门禁的
 * 20 字节上限。C 标识符取短名、汇编符号仍按 --wrap 约定映射，门禁与
 * 链接器各取所需，不靠台账豁免。 */
#ifdef SCHED_CLOCK_DIRECT_OVERRIDE
uint64_t airy_time_wall_ms(void)
{
    return g_wall_ms;
}
#else
uint64_t airy_test_wall_ms(void) __asm__("__wrap_airy_time_wall_ms");

uint64_t airy_test_wall_ms(void)
{
    return g_wall_ms;
}
#endif

static int expect_left(const char *name, uint32_t budget)
{
    uint64_t t0 = airy_time_ms();
    struct timespec ts = {0, 5 * 1000 * 1000}; /* 让 5ms 真实时间过去 */

    nanosleep(&ts, NULL);

    uint32_t left = sched_disp_left(budget, t0);
    if (left == 0 || left > budget) {
        printf("FAIL %s: budget=%u left=%u\n", name, budget, left);
        return 1;
    }
    printf("PASS %s: budget=%u left=%u\n", name, budget, left);
    return 0;
}

int main(void)
{
    int failed = 0;

    g_wall_ms = 0; /* 墙钟回拨到 epoch */
    failed |= expect_left("backward-jump", 500);

    g_wall_ms = UINT64_MAX; /* 墙钟前跳到极大值 */
    failed |= expect_left("forward-jump", 500);

    return failed;
}
