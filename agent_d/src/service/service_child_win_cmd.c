// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_child_win_cmd.c
 * @brief Windows agent runner 子进程命令行构造域：MSVCRT argv 转义与缓冲写入
 *
 * 从 service_child_win.c 拆出的纯字符串构造面，不依赖 Windows API，仍按
 * 同平台守卫编译（非 Windows 为空翻译单元）；规格 JSON 以单参数原样传入，
 * 由主传输的 win_launch 消费。
 */

#include "service_child_win_internal.h"

#ifdef _WIN32

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} win_cmd_t;

static int cmd_put(win_cmd_t *c, char ch)
{
    if (c->len + 1 >= c->cap)
        return -1;
    c->buf[c->len++] = ch;
    c->buf[c->len] = '\0';
    return 0;
}

static int cmd_putn(win_cmd_t *c, char ch, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (cmd_put(c, ch) != 0)
            return -1;
    }
    return 0;
}

/* Append one argument wrapped in double quotes. Escaping follows the MSVCRT
 * parsing rules so a spec JSON full of quotes/backslashes survives intact:
 *   - n backslashes followed by '"'  -> 2n backslashes + '"' (delimiter);
 *   - n backslashes at end of arg    -> 2n backslashes before closing quote;
 *   - backslashes elsewhere          -> emitted verbatim. */
static int cmd_append_arg(win_cmd_t *c, const char *arg)
{
    if (c->len > 0 && cmd_put(c, ' ') != 0)
        return -1;
    if (cmd_put(c, '"') != 0)
        return -1;

    size_t bs = 0;
    for (const char *p = arg;; p++) {
        if (*p == '\\') {
            bs++;
            continue;
        }
        if (*p == '\0') {
            if (cmd_putn(c, '\\', bs * 2) != 0)
                return -1;
            break;
        }
        if (*p == '"') {
            if (cmd_putn(c, '\\', bs * 2 + 1) != 0)
                return -1;
            if (cmd_put(c, '"') != 0)
                return -1;
            bs = 0;
            continue;
        }
        if (cmd_putn(c, '\\', bs) != 0)
            return -1;
        bs = 0;
        if (cmd_put(c, *p) != 0)
            return -1;
    }
    return cmd_put(c, '"');
}

int win_cmd_build(char *buf, size_t cap, const char *exe, const char *spec, int run_python,
                  int use_launcher)
{
    if (!buf || cap == 0)
        return -1;
    win_cmd_t cmd;
    cmd.cap = cap;
    cmd.len = 0;
    cmd.buf = buf;
    buf[0] = '\0';

    int bad = 0;
    bad |= cmd_append_arg(&cmd, exe);
    if (run_python) {
        if (use_launcher)
            bad |= cmd_append_arg(&cmd, "-3");
        bad |= cmd_append_arg(&cmd, "-m");
        bad |= cmd_append_arg(&cmd, "airymax_agents.runner");
    }
    bad |= cmd_append_arg(&cmd, "--spec");
    bad |= cmd_append_arg(&cmd, spec);
    return bad ? -1 : 0;
}

#else /* !_WIN32 */

/* Avoid an empty translation unit under -Wpedantic on POSIX. */
typedef int agent_child_win_cmd_unused_t;

#endif /* _WIN32 */
