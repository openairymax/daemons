// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/** @file test_fs_bounds.c
 *  @brief fs_read 截断边界：4095/4096/4097 不误报截断，超 1MB 标记不越界。
 */

#include "builtin/builtin_fs_internal.h"
#include "tool_service_types.h"
#include "error.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#define FB_MKDIR(p) mkdir((p), 0700)
#define FB_RMDIR(p) rmdir((p))
#define FB_SETENV(k, v) setenv((k), (v), 1)
#define FB_GETPID() getpid()
#define FB_UNLINK(p) unlink((p))
#else
#include <direct.h>
#include <process.h>
#define FB_MKDIR(p) _mkdir((p))
#define FB_RMDIR(p) _rmdir((p))
#define FB_SETENV(k, v) _putenv_s((k), (v))
#define FB_GETPID() _getpid()
#define FB_UNLINK(p) remove((p))
#endif

static char g_dir[256];
static int g_fail = 0;

#define FB_CHECK(c)                                                           \
    do {                                                                      \
        if (!(c)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);    \
            g_fail++;                                                         \
        }                                                                     \
    } while (0)

static int write_file(const char *path, size_t size)
{
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -1;
    for (size_t i = 0; i < size; i++) {
        if (fputc('a', fp) == EOF) {
            fclose(fp);
            return -1;
        }
    }
    return fclose(fp);
}

static char *read_path(const char *path, size_t *out_len, int *rc)
{
    char params[512];
    tool_result_t res;
    memset(&res, 0, sizeof(res));
    snprintf(params, sizeof(params), "{\"path\":\"%s\"}", path);
    *rc = fs_read_tool(params, 1000, &res);
    char *out = res.output;
    *out_len = out ? strlen(out) : 0;
    free(res.error);
    return out;
}

static void check_exact(size_t size)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/f%zu", g_dir, size);
    FB_CHECK(write_file(path, size) == 0);
    size_t len = 0;
    int rc = -1;
    char *out = read_path(path, &len, &rc);
    FB_CHECK(rc == AIRY_OK && out != NULL && len == size);
    FB_CHECK(out == NULL || strstr(out, "truncated") == NULL);
    free(out);
}

int main(void)
{
    const char *base = getenv("TMPDIR");
    if (!base || !base[0])
        base = getenv("TEMP");
    if (!base || !base[0])
        base = getenv("TMP");
    if (!base || !base[0])
        base = ".";
    snprintf(g_dir, sizeof(g_dir), "%s/airy_fs_bounds_%d", base, (int)FB_GETPID());
    if (FB_MKDIR(g_dir) != 0) {
        fprintf(stderr, "skip: cannot create temp dir\n");
        return 0;
    }
    FB_SETENV("AIRY_TOOL_SANDBOX_WORKSPACE", g_dir);
    check_exact(4095);
    check_exact(4096);
    check_exact(4097);

    char big[512];
    snprintf(big, sizeof(big), "%s/fbig", g_dir);
    FB_CHECK(write_file(big, (size_t)BUILTIN_OUTPUT_CAP + 100) == 0);
    size_t len = 0;
    int rc = -1;
    char *out = read_path(big, &len, &rc);
    FB_CHECK(rc == AIRY_OK && out != NULL);
    FB_CHECK(out == NULL || strstr(out, "truncated") != NULL);
    FB_CHECK(len <= (size_t)BUILTIN_OUTPUT_CAP - 1);
    free(out);

    FB_UNLINK(big);
    snprintf(big, sizeof(big), "%s/f4095", g_dir);
    FB_UNLINK(big);
    snprintf(big, sizeof(big), "%s/f4096", g_dir);
    FB_UNLINK(big);
    snprintf(big, sizeof(big), "%s/f4097", g_dir);
    FB_UNLINK(big);
    FB_RMDIR(g_dir);
    if (g_fail == 0)
        printf("PASS test_fs_bounds\n");
    return g_fail == 0 ? 0 : 1;
}
