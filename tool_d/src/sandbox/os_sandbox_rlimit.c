// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

//
// @file os_sandbox_rlimit.c
// @brief POSIX 资源上限机制：CORE 清零 + 可选 AS + NOFILE/NPROC/CPU
//
// 上限取值与「0 = 不限制」的语义属于策略，由 os_sandbox.c 从环境解析；
// 本文件只负责把已解析的上限落到进程。Linux 与 macOS 共用同一机制，
// 差异仅在 RLIMIT_AS 的可用性：macOS 无地址空间上限，调用方传
// with_as=0，由策略层记录内存上限未被强制的事实。
//
// 失败关闭：任一 setrlimit 失败即返回 -1，调用方拒绝执行子进程。

#include "os_sandbox_internal.h"

#if !defined(_WIN32)

#include <stdint.h>
#include <sys/resource.h>

static int rl_set(int resource, rlim_t value)
{
    struct rlimit rl;

    if (getrlimit(resource, &rl) != 0) {
        return -1;
    }
    /* 配置值是"至多"语义：超过进程 hard limit 时钳到 hard，而不是把
     * rlim_max 一起抬高触发 EPERM，后者会让沙箱直接拒绝执行。 */
    if (rl.rlim_max != RLIM_INFINITY && value > rl.rlim_max) {
        value = rl.rlim_max;
    }
    /* soft/hard 同步下调：只降 soft 时进程可在 exec 前把 hard 当上限
     * 重新抬高 soft，资源上限形同虚设。 */
    rl.rlim_cur = value;
    rl.rlim_max = value;
    return setrlimit(resource, &rl) == 0 ? 0 : -1;
}

int osb_rl_apply(const os_sandbox_cfg_t *cfg, int with_as)
{
    if (!cfg) {
        return -1;
    }

    /* 核心转储清零：崩溃产物可能携带沙箱内敏感数据，且大 core 会
     * 耗尽工作区磁盘。该限值尽力而为，失败不回退（与既有行为一致）。 */
    (void)rl_set(RLIMIT_CORE, 0);

    if (cfg->mem_limit_mb > 0) {
        uint64_t mb = cfg->mem_limit_mb;
        if (mb > (UINT64_MAX >> 20)) {
            mb = UINT64_MAX >> 20;
        }
#if defined(__APPLE__)
        /* macOS 无 RLIMIT_AS，用 RLIMIT_DATA 近似约束堆/数据段上限。 */
        (void)with_as;
        if (rl_set(RLIMIT_DATA, (rlim_t)(mb << 20)) != 0) {
            return -1;
        }
#else
        if (with_as && rl_set(RLIMIT_AS, (rlim_t)(mb << 20)) != 0) {
            return -1;
        }
#endif
    }
    if (cfg->nofile_limit > 0 &&
        rl_set(RLIMIT_NOFILE, (rlim_t)cfg->nofile_limit) != 0) {
        return -1;
    }
    if (cfg->nproc_limit > 0 &&
        rl_set(RLIMIT_NPROC, (rlim_t)cfg->nproc_limit) != 0) {
        return -1;
    }
    if (cfg->cpu_limit_sec > 0 &&
        rl_set(RLIMIT_CPU, (rlim_t)cfg->cpu_limit_sec) != 0) {
        return -1;
    }
    return 0;
}

#else

typedef int osb_rlimit_anchor_t;

#endif /* !_WIN32 */
