/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_security_rotate_base.c
 * @brief daemon 安全域 - 审计日志轮转基础域（0.1.21 §45.194 自
 *        daemon_security_rotate.c 拆出）。
 *
 * 承载三端一致的平台小件（刷盘、定长、常量时间比较、路径切分）、
 * 轮转密钥的定位/首建/读取，以及成对流开关与失败回收。本域无策略落点，
 * 行为与拆件前逐行等价。
 */

#include "daemon_security_rotate_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef AIRY_HAS_OPENSSL
#include <openssl/rand.h>
#endif

int rot_sync(FILE *fp)
{
    if (!fp) {
        return -1;
    }
    if (fflush(fp) != 0) {
        return -1;
    }
#ifdef _WIN32
    return _commit(_fileno(fp)) == 0 ? 0 : -1;
#else
    return fsync(fileno(fp)) == 0 ? 0 : -1;
#endif
}

unsigned long long rot_size(FILE *fp)
{
    if (!fp) {
        return 0;
    }
#ifdef _WIN32
    if (_fseeki64(fp, 0, SEEK_END) != 0) {
        return 0;
    }
    __int64 n = _ftelli64(fp);
    return n > 0 ? (unsigned long long)n : 0;
#else
    if (fseeko(fp, 0, SEEK_END) != 0) {
        return 0;
    }
    off_t n = ftello(fp);
    return n > 0 ? (unsigned long long)n : 0;
#endif
}

int rot_eq(const unsigned char *a, const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static void rot_copy(unsigned char *dst, const unsigned char *src, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        dst[i] = src[i];
    }
}

void rot_split(char *dir, size_t dir_cap, char *base, size_t base_cap, const char *path)
{
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (!slash || (bslash && bslash > slash)) {
        slash = bslash;
    }
#endif
    if (!slash) {
        snprintf(dir, dir_cap, ".");
        snprintf(base, base_cap, "%s", path);
        return;
    }
    size_t dlen = (size_t)(slash - path);
    if (dlen >= dir_cap) {
        dlen = dir_cap - 1;
    }
    for (size_t i = 0; i < dlen; i++) {
        dir[i] = path[i];
    }
    dir[dlen] = '\0';
    snprintf(base, base_cap, "%s", slash + 1);
}

/* ---- 密钥：env 指定优先，否则审计目录内自动生成（0600） ---- */
const char *rot_key_path(void)
{
    const char *env = getenv("AIRY_AUDIT_KEY_FILE");
    if (env && env[0]) {
        return env;
    }
    return g_security_ctx.audit_key_path[0] ? g_security_ctx.audit_key_path : NULL;
}

int rot_key_load(const char *path, unsigned char key[ROT_KEY_LEN])
{
    if (!path) {
        return -1;
    }
    FILE *fp = fopen(path, "rb");
    if (fp) {
        size_t n = fread(key, 1, ROT_KEY_LEN, fp);
        fclose(fp);
        return n == ROT_KEY_LEN ? 0 : -1;
    }
#ifdef AIRY_HAS_OPENSSL
    unsigned char fresh[ROT_KEY_LEN];
    if (RAND_bytes(fresh, ROT_KEY_LEN) != 1) {
        return -1;
    }
    fp = fopen(path, "wbx");
    if (!fp) {
        /* 并发首建：让先创建者胜出，读取其密钥。 */
        fp = fopen(path, "rb");
        if (!fp) {
            return -1;
        }
        size_t n = fread(key, 1, ROT_KEY_LEN, fp);
        fclose(fp);
        return n == ROT_KEY_LEN ? 0 : -1;
    }
    size_t n = fwrite(fresh, 1, ROT_KEY_LEN, fp);
    fflush(fp);
    fclose(fp);
#ifndef _WIN32
    chmod(path, 0600);
#else
    _chmod(path, _S_IREAD | _S_IWRITE);
#endif
    if (n != ROT_KEY_LEN) {
        return -1;
    }
    rot_copy(key, fresh, ROT_KEY_LEN);
    return 0;
#else
    return -1;
#endif
}

int rot_key_ready(unsigned char key[ROT_KEY_LEN])
{
    return rot_key_load(rot_key_path(), key);
}

int rot_open_pair(const char *src, const char *dst, FILE **in, FILE **out)
{
    *in = fopen(src, "rb");
    if (!*in) {
        return -1;
    }
    *out = fopen(dst, "wb");
    if (!*out) {
        fclose(*in);
        *in = NULL;
        return -1;
    }
    return 0;
}

int rot_close_pair(FILE *in, FILE *out, const char *dst, int rc)
{
    if (in) {
        fclose(in);
    }
    if (out) {
        fclose(out);
    }
    if (rc != 0) {
        remove(dst);
    }
    return rc;
}
