/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/* @file os_sandbox_internal.h */

#ifndef AIRY_RT_TOOL_OS_SANDBOX_INTERNAL_H
#define AIRY_RT_TOOL_OS_SANDBOX_INTERNAL_H

#include "os_sandbox.h"

/* 机制面私有契约：只在 sandbox/ 内部可见。策略与公共入口仍由
 * os_sandbox.h / os_sandbox.c 持有，避免平台机制头外溢为模块公共面。 */

#if !defined(_WIN32)
/* POSIX 资源上限：CORE 清零 + 可选 RLIMIT_AS（with_as=0 的平台跳过，
 * macOS 无地址空间上限）+ NOFILE/NPROC/CPU。0 表示该项不限制。
 * 任一 setrlimit 失败即返回 -1，由调用方按失败关闭处理。 */
int osb_rl_apply(const os_sandbox_cfg_t *cfg, int with_as);
#endif

int osb_apply_linux(const os_sandbox_cfg_t *cfg);
int osb_apply_mac(const os_sandbox_cfg_t *cfg);
int osb_apply_win(const os_sandbox_cfg_t *cfg);

#endif /* AIRY_RT_TOOL_OS_SANDBOX_INTERNAL_H */
