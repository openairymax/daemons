/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_security_rotate_int.h
 * @brief 审计日志轮转分域拆件的内部契约头（0.1.21 §45.194）。
 *
 * 仅由 daemon_security_rotate*.c 三个实现文件包含，不对外暴露：
 *   - daemon_security_rotate_base.c    平台小件、密钥与成对流
 *   - daemon_security_rotate_codec.c   zstd 压缩与 AES-256-GCM 加解密
 *   - daemon_security_rotate.c         策略、备份命名、裁剪、轮转与还原主流程
 *
 * 公共调用面仍由 daemon_security_internal.h 的 aud_rot_* 四个函数承担。
 */

#ifndef AIRY_RT_DAEMON_COMMON_DAEMON_SECURITY_ROTATE_INT_H
#define AIRY_RT_DAEMON_COMMON_DAEMON_SECURITY_ROTATE_INT_H

#include "daemon_security_internal.h"

#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ROT_SCAN_MAX 512
#define ROT_NAME_MAX 300
#define ROT_CHUNK (64 * 1024)
#define ROT_KEY_LEN 32
#define ROT_IV_LEN 12
#define ROT_TAG_LEN 16
#define ROT_MAGIC "AIRYAUD1"
#define ROT_MAGIC_LEN 8

/* ---- base：平台小件 ---- */
int rot_sync(FILE *fp);
unsigned long long rot_size(FILE *fp);
int rot_eq(const unsigned char *a, const unsigned char *b, size_t n);
void rot_split(char *dir, size_t dir_cap, char *base, size_t base_cap, const char *path);

/* ---- base：密钥与成对流 ---- */
const char *rot_key_path(void);
int rot_key_load(const char *path, unsigned char key[ROT_KEY_LEN]);
int rot_key_ready(unsigned char key[ROT_KEY_LEN]);
int rot_open_pair(const char *src, const char *dst, FILE **in, FILE **out);
int rot_close_pair(FILE *in, FILE *out, const char *dst, int rc);

/* ---- codec：压缩与加密 ---- */
#ifdef AIRY_HAS_ZSTD
int rot_zstd_pack(const char *src, const char *dst);
int rot_zstd_unpack(const char *src, const char *dst);
#endif
#ifdef AIRY_HAS_OPENSSL
int rot_aes_pack(const char *src, const char *dst);
int rot_aes_unpack(const char *src, const char *dst);
#endif

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_COMMON_DAEMON_SECURITY_ROTATE_INT_H */
