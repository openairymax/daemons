/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_security_rotate.c
 * @brief daemon 安全域 - 审计日志轮转（agentrt-log-rotator 机制件）。
 *
 * A-3 根因：审计写入与分层日志是两套设施，审计侧只有裸 fwrite，没有
 * size 检查、轮转与加密，实测增长到 8 MiB 仍无上限。分层日志的
 * logging_backend_file 是模块级全局单例、无 per-file 实例 API，且契约
 * 参数（10MB×5、明文）与审计（500MB/天、365 份、zstd+加密）完全不同，
 * 因此按 §17.1 A-3 优选方案 (b) 实现独立轮转件，不复用前者。
 *
 * 机制/策略分离：本文件只提供轮转机制与契约默认值；上限、保留份数、
 * 压缩/加密开关经 aud_rot_policy() 从环境变量读入，由
 * daemon_security_init() 落进上下文，审计写入路径只问「是否超限」。
 *
 * 备份次序固定为「先压缩、后加密」，还原按相反次序执行：
 *   daemon_audit.log.<UTC>.zst.enc
 * 无 zstd 构建退化为明文备份，无 OpenSSL 构建退化为不加密，二者都只在
 * 编译期能力缺失时发生，运行期不做静默降级。
 *
 * 0.1.21 §45.194 分域拆件：平台小件/密钥/成对流迁至
 * daemon_security_rotate_base.c，zstd/AES 编解码迁至
 * daemon_security_rotate_codec.c，本文件保留策略、备份命名、裁剪、
 * 轮转与取证还原主流程。
 */

#include "daemon_security_rotate_int.h"

#include "airy_dirent.h"
#include "airy_memory.h"
#include "error.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const unsigned char rot_zstd_magic[4] = {0x28, 0xB5, 0x2F, 0xFD};

/* ---- 策略：契约默认值 + 排障用 env 覆盖 ---- */
void aud_rot_policy(audit_rot_policy_t *out)
{
    if (!out) {
        return;
    }
    out->max_bytes = AUD_MAX_BYTES_DEF;
    out->keep_files = AUD_KEEP_FILES_DEF;
    out->compress = 0;
    out->encrypt = 0;
#ifdef AIRY_HAS_ZSTD
    out->compress = 1;
#endif
#ifdef AIRY_HAS_OPENSSL
    out->encrypt = 1;
#endif

    const char *s = getenv("AIRY_AUDIT_MAX_BYTES");
    if (s && s[0]) {
        out->max_bytes = strtoull(s, NULL, 10);
    }
    s = getenv("AIRY_AUDIT_KEEP_FILES");
    if (s && s[0]) {
        unsigned long v = strtoul(s, NULL, 10);
        if (v > 0 && v <= ROT_SCAN_MAX) {
            out->keep_files = (unsigned int)v;
        }
    }
    s = getenv("AIRY_AUDIT_COMPRESS");
    if (s && s[0] == '0') {
        out->compress = 0;
    }
    s = getenv("AIRY_AUDIT_ENCRYPT");
    if (s && s[0] == '0') {
        out->encrypt = 0;
    }
}

/* ---- 备份命名：<log>.<UTC>[-n][.zst][.enc] ---- */
static int rot_backup(char *out, size_t cap, const char *path, int zst, int enc)
{
    time_t now = time(NULL);
    struct tm tm_utc;
#ifdef _WIN32
    if (gmtime_s(&tm_utc, &now) != 0) {
        return -1;
    }
#else
    if (!gmtime_r(&now, &tm_utc)) {
        return -1;
    }
#endif
    for (int seq = 0; seq < 100; seq++) {
        char stamp[32];
        strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &tm_utc);
        if (seq == 0) {
            snprintf(out, cap, "%s.%s%s%s", path, stamp, zst ? ".zst" : "", enc ? ".enc" : "");
        } else {
            snprintf(out, cap, "%s.%s-%d%s%s", path, stamp, seq, zst ? ".zst" : "",
                     enc ? ".enc" : "");
        }
        FILE *probe = fopen(out, "rb");
        if (!probe) {
            return 0;
        }
        fclose(probe);
    }
    return -1;
}

/* ---- 保留份数裁剪：按文件名字典序（时间戳可排序）删最旧 ---- */
static int rot_cmp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void rot_prune(const char *dir, const char *base, unsigned int keep)
{
    char prefix[ROT_NAME_MAX];
    snprintf(prefix, sizeof(prefix), "%s.", base);
    size_t plen = strlen(prefix);

    char *slots = AIRY_MALLOC((size_t)ROT_SCAN_MAX * ROT_NAME_MAX);
    if (!slots) {
        return;
    }
    size_t count = 0;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *ent = NULL;
        while ((ent = readdir(d)) != NULL && count < ROT_SCAN_MAX) {
            if (strncmp(ent->d_name, prefix, plen) != 0) {
                continue;
            }
            snprintf(slots + count * ROT_NAME_MAX, ROT_NAME_MAX, "%s", ent->d_name);
            count++;
        }
        closedir(d);
    }
    if (count > keep) {
        qsort(slots, count, ROT_NAME_MAX, rot_cmp);
        for (size_t i = 0; i + keep < count; i++) {
            char victim[ROT_NAME_MAX + 300];
            snprintf(victim, sizeof(victim), "%s/%s", dir, slots + i * ROT_NAME_MAX);
            remove(victim);
        }
    }
    AIRY_FREE(slots);
}

/* ---- 轮转主流程（持锁调用） ---- */
static int rot_file(void)
{
    audit_rot_policy_t *p = &g_security_ctx.audit_rot;
    const char *log = g_security_ctx.audit_log_path;
    char dir[300];
    char base[ROT_NAME_MAX];
    char final[600];
    rot_split(dir, sizeof(dir), base, sizeof(base), log);

    if (g_security_ctx.audit_fp) {
        rot_sync(g_security_ctx.audit_fp);
        fclose(g_security_ctx.audit_fp);
        g_security_ctx.audit_fp = NULL;
    }

    int zst = p->compress ? 1 : 0;
    int enc = p->encrypt ? 1 : 0;
    int rc = -1;
    if (rot_backup(final, sizeof(final), log, zst, enc) == 0) {
        if (zst) {
            char packed[600];
            snprintf(packed, sizeof(packed), "%s.part", final);
#ifdef AIRY_HAS_ZSTD
            if (rot_zstd_pack(log, packed) == 0) {
                if (enc) {
#ifdef AIRY_HAS_OPENSSL
                    rc = rot_aes_pack(packed, final);
#endif
                } else {
                    remove(final);
                    rc = rename(packed, final) == 0 ? 0 : -1;
                }
            }
#endif
            remove(packed);
            if (rc == 0) {
                remove(log);
            }
        } else if (enc) {
#ifdef AIRY_HAS_OPENSSL
            rc = rot_aes_pack(log, final);
#endif
            if (rc == 0) {
                remove(log);
            }
        } else {
            rc = rename(log, final) == 0 ? 0 : -1;
        }
    }

    if (rc != 0) {
        SVC_LOG_WARN("audit rotate FAILED for %s — keep appending (no data loss)", log);
    } else {
        rot_prune(dir, base, p->keep_files);
        SVC_LOG_INFO("audit rotated: %s -> %s", log, final);
    }

    g_security_ctx.audit_fp = fopen(log, "a");
    g_security_ctx.audit_bytes = 0;
    if (!g_security_ctx.audit_fp) {
        SVC_LOG_WARN("audit reopen failed after rotation: %s", log);
        return -1;
    }
    return rc;
}

int aud_rot_init(void)
{
    aud_rot_policy(&g_security_ctx.audit_rot);
    g_security_ctx.audit_key_path[0] = '\0';

    const char *env_key = getenv("AIRY_AUDIT_KEY_FILE");
    if (g_security_ctx.audit_rot.encrypt) {
        if (env_key && env_key[0]) {
            snprintf(g_security_ctx.audit_key_path, sizeof(g_security_ctx.audit_key_path), "%s",
                     env_key);
        } else {
            char dir[300];
            char base[ROT_NAME_MAX];
            rot_split(dir, sizeof(dir), base, sizeof(base), g_security_ctx.audit_log_path);
            snprintf(g_security_ctx.audit_key_path, sizeof(g_security_ctx.audit_key_path),
                     "%s/.audit.key", dir);
        }
        unsigned char probe[ROT_KEY_LEN];
        if (rot_key_load(rot_key_path(), probe) != 0) {
            /* 安全断言（O-63）：请求加密但密钥不可用，禁止静默降级为
             * 明文轮转。保持 encrypt 位——rot_file 的加密分支随之失败，
             * 原日志继续追加（不丢审计、不产出明文备份），由运维补齐
             * 密钥后自动恢复；此处返回错误让启动面可观测。 */
            SVC_LOG_ERROR("audit encryption requested but key unavailable (%s) — "
                          "refusing plaintext downgrade, rotation fails closed",
                          rot_key_path() ? rot_key_path() : "(unset)");
            return -1;
        }
    }

    g_security_ctx.audit_bytes = rot_size(g_security_ctx.audit_fp);
    if (g_security_ctx.audit_rot.max_bytes == 0) {
        SVC_LOG_WARN("audit rotation DISABLED by AIRY_AUDIT_MAX_BYTES=0 (troubleshooting only)");
    } else if (g_security_ctx.audit_bytes > g_security_ctx.audit_rot.max_bytes) {
        SVC_LOG_INFO("audit file above cap at startup, rotating before first append");
    }
    return 0;
}

int aud_rot_apply(unsigned long long pending)
{
    const audit_rot_policy_t *p = &g_security_ctx.audit_rot;
    if (!g_security_ctx.audit_fp || p->max_bytes == 0) {
        return 0;
    }
    if (g_security_ctx.audit_bytes + pending <= p->max_bytes) {
        return 0;
    }
    return rot_file() == 0 ? 0 : -1;
}

/* ---- 取证还原：解密 → 解压 ---- */
static int rot_copy_file(const char *src, const char *dst)
{
    FILE *in = NULL;
    FILE *out = NULL;
    if (rot_open_pair(src, dst, &in, &out) != 0) {
        return -1;
    }
    char buf[ROT_CHUNK];
    size_t n = 0;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = 0;
            break;
        }
    }
    return rot_close_pair(in, out, dst, ok ? 0 : -1);
}

int aud_rot_restore(const char *backup, const char *out_path)
{
    if (!backup || !out_path) {
        return -1;
    }
    FILE *fp = fopen(backup, "rb");
    if (!fp) {
        return -1;
    }
    unsigned char head[8] = {0};
    size_t n = fread(head, 1, sizeof(head), fp);
    fclose(fp);
    if (n < 4) {
        return -1;
    }

    char stage[600];
    snprintf(stage, sizeof(stage), "%s.stage", out_path);
    int enc = rot_eq(head, (const unsigned char *)ROT_MAGIC, ROT_MAGIC_LEN) ? 1 : 0;
    const char *plain = backup;
    if (enc) {
#ifdef AIRY_HAS_OPENSSL
        if (rot_aes_unpack(backup, stage) != 0) {
            return -1;
        }
        plain = stage;
#else
        return -1;
#endif
    }

    fp = fopen(plain, "rb");
    if (!fp) {
        if (enc) {
            remove(stage);
        }
        return -1;
    }
    unsigned char zhead[4] = {0};
    size_t zn = fread(zhead, 1, sizeof(zhead), fp);
    fclose(fp);

    int rc;
    if (zn == 4 && rot_eq(zhead, rot_zstd_magic, 4)) {
#ifdef AIRY_HAS_ZSTD
        rc = rot_zstd_unpack(plain, out_path);
#else
        rc = -1;
#endif
    } else {
        rc = rot_copy_file(plain, out_path);
    }
    if (enc) {
        remove(stage);
    }
    return rc;
}
