/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service_child_win_internal.h
 * @brief Windows agent 子进程传输内部契约（service_child_win.c 与 _win_cmd.c 共用）。
 *
 * Windows 命令行容量常量与 MSVCRT argv 转义构造入口仅在本模块内可见，
 * 不对外导出；命令文本仍是 spec JSON 原样单参传入，格式须与主传输一致。
 */

#ifndef AIRY_RT_DAEMON_AGENT_D_SERVICE_CHILD_WIN_INTERNAL_H
#define AIRY_RT_DAEMON_AGENT_D_SERVICE_CHILD_WIN_INTERNAL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Windows command lines are capped at 32767 characters; the spec JSON is
 * passed verbatim as one argument, so keep a headroomed fixed buffer. */
#define WIN_CMD_MAX 32768

/* Build the full command line into buf (NUL-terminated); returns 0 on success,
 * -1 when the buffer would overflow. */
int win_cmd_build(char *buf, size_t cap, const char *exe, const char *spec, int run_python,
                  int use_launcher);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_AGENT_D_SERVICE_CHILD_WIN_INTERNAL_H */
