/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file builtin_result_internal.h
 * @brief Built-in tool receipt mechanism: the three uniform result shapes.
 *
 *        Every tool entry ends in one of three receipts: a hard failure
 *        that aborts the dispatch with an error code, a soft failure the
 *        calling model can observe and adjust from (AIRY_OK +
 *        err_code=GENERIC_FAIL + exit_code=1), or a success carrying output.
 *        These helpers format all three in one place (message buffer sized to
 *        the family's 512-byte convention) so each tool keeps only its
 *        business checks. btool_finish() additionally closes the shared
 *        process-capture exit: adopt the captured output, mirror the
 *        exit code and attach the failure message on non-zero exits.
 */

#ifndef AIRY_RT_TOOL_BUILTIN_RESULT_INTERNAL_H
#define AIRY_RT_TOOL_BUILTIN_RESULT_INTERNAL_H

#include "builtin/builtin_limits_internal.h"

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Append a one-shot truncation notice after the fact. Both the scanning
 * tools (deadline bail-out) and the process runners (cap hit) end their
 * output with the same mark; the declaration rides the family prelude so
 * neither side pulls in the other's buffer contract. */
void builtin_append_trunc_mark(char *buf, size_t cap, size_t len, const char *mark);

static inline void btool_verrf(tool_result_t *res, const char *fmt, va_list ap)
{
    char err[512];
    vsnprintf(err, sizeof(err), fmt, ap);
    res->error = AIRY_STRDUP(err);
}

static inline int btool_fail(tool_result_t *res, int rc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    btool_verrf(res, fmt, ap);
    va_end(ap);
    res->err_code = (rc < 0) ? rc : AIRY_ERR_GENERIC_FAIL;
    return rc;
}

/* Shared JSON params guard for built-in tools: parse failure always ends
 * with the same hard receipt; call sites only open the parsed object. */
#define BT_JSON_GUARD(root, js, res)                                                              \
    do {                                                                                          \
        CJSON_PARSE_GUARD(root, js, {                                                             \
            return btool_fail(res, AIRY_ERR_PARSE_ERROR, "Invalid params JSON");                  \
        });                                                                                       \
    } while (0)

static inline int btool_soft(tool_result_t *res, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    btool_verrf(res, fmt, ap);
    va_end(ap);
    res->err_code = AIRY_ERR_GENERIC_FAIL;
    res->exit_code = 1;
    return AIRY_OK;
}

static inline int btool_okf(tool_result_t *res, const char *fmt, ...)
{
    char out[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out, sizeof(out), fmt, ap);
    va_end(ap);
    res->output = AIRY_STRDUP(out);
    res->err_code = AIRY_OK;
    res->exit_code = 0;
    return AIRY_OK;
}

static inline int btool_okout(tool_result_t *res, char *out)
{
    res->output = out;
    res->err_code = AIRY_OK;
    res->exit_code = 0;
    return AIRY_OK;
}

static inline int btool_finish(tool_result_t *res, char *out, int exit_code, const char *what)
{
    res->output = out ? out : AIRY_STRDUP("");
    /* O-1：取消（-3）不是「程序以 -3 退出」，按取消上报，作业句柄才能映射
     * cancelled；git/priv 与 shell 共用本收尾点，语义一处定义。 */
    if (exit_code == BUILTIN_RC_CANCELED) {
        res->err_code = AIRY_ERR_CANCELED;
        res->exit_code = -1;
        res->error = AIRY_STRDUP("Command cancelled by request");
        return AIRY_OK;
    }
    res->err_code = (exit_code == 0) ? AIRY_OK : AIRY_ERR_GENERIC_FAIL;
    res->exit_code = exit_code;
    if (exit_code != 0) {
        char err[512];
        snprintf(err, sizeof(err), "%s exited with code %d", what, exit_code);
        res->error = AIRY_STRDUP(err);
    }
    return AIRY_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_TOOL_BUILTIN_RESULT_INTERNAL_H */
