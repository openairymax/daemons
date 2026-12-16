/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_security_rotate_codec.c
 * @brief daemon 安全域 - 审计轮转编解码域（0.1.21 §45.194 自
 *        daemon_security_rotate.c 拆出）。
 *
 * 承载 zstd 流式压缩/解压与 AES-256-GCM 流式加/解密。能力缺失时由
 * AIRY_HAS_ZSTD / AIRY_HAS_OPENSSL 在编译期决定，运行期不做静默降级。
 * 行为与拆件前逐行等价。
 */

#include "daemon_security_rotate_int.h"

#include "airy_memory.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef AIRY_HAS_ZSTD
#include <zstd.h>
#endif
#ifdef AIRY_HAS_OPENSSL
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

/* ---- zstd 流式压缩 ---- */
#ifdef AIRY_HAS_ZSTD
int rot_zstd_pack(const char *src, const char *dst)
{
    FILE *in = NULL;
    FILE *out = NULL;
    if (rot_open_pair(src, dst, &in, &out) != 0) {
        return -1;
    }
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    void *ibuf = AIRY_MALLOC(ROT_CHUNK);
    void *obuf = AIRY_MALLOC(ROT_CHUNK);
    int rc = -1;
    if (cctx && ibuf && obuf &&
        !ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 3))) {
        int ok = 1;
        size_t n = 0;
        while ((n = fread(ibuf, 1, ROT_CHUNK, in)) > 0) {
            ZSTD_inBuffer inb = {ibuf, n, 0};
            while (inb.pos < inb.size) {
                ZSTD_outBuffer outb = {obuf, ROT_CHUNK, 0};
                size_t r = ZSTD_compressStream2(cctx, &outb, &inb, ZSTD_e_continue);
                if (ZSTD_isError(r) || fwrite(obuf, 1, outb.pos, out) != outb.pos) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) {
                break;
            }
        }
        if (ok && ferror(in)) {
            ok = 0;
        }
        ZSTD_inBuffer fin = {ibuf, 0, 0};
        size_t left = 1;
        while (ok && left != 0) {
            ZSTD_outBuffer outb = {obuf, ROT_CHUNK, 0};
            left = ZSTD_compressStream2(cctx, &outb, &fin, ZSTD_e_end);
            if (ZSTD_isError(left) || fwrite(obuf, 1, outb.pos, out) != outb.pos) {
                ok = 0;
            }
        }
        if (ok && rot_sync(out) == 0) {
            rc = 0;
        }
    }
    if (cctx) {
        ZSTD_freeCCtx(cctx);
    }
    AIRY_FREE(ibuf);
    AIRY_FREE(obuf);
    return rot_close_pair(in, out, dst, rc);
}
#endif

/* ---- AES-256-GCM 流式加密 ---- */
#ifdef AIRY_HAS_OPENSSL
int rot_aes_pack(const char *src, const char *dst)
{
    unsigned char key[ROT_KEY_LEN];
    if (rot_key_ready(key) != 0) {
        return -1;
    }
    FILE *in = NULL;
    FILE *out = NULL;
    if (rot_open_pair(src, dst, &in, &out) != 0) {
        return -1;
    }
    unsigned char iv[ROT_IV_LEN];
    unsigned char tag[ROT_TAG_LEN];
    unsigned char *ibuf = AIRY_MALLOC(ROT_CHUNK);
    unsigned char *obuf = AIRY_MALLOC(ROT_CHUNK + ROT_TAG_LEN);
    EVP_CIPHER_CTX *ectx = EVP_CIPHER_CTX_new();
    int rc = -1;
    int ok = (RAND_bytes(iv, ROT_IV_LEN) == 1) && ibuf && obuf && ectx &&
             EVP_EncryptInit_ex(ectx, EVP_aes_256_gcm(), NULL, key, iv) == 1;
    if (ok && fwrite(ROT_MAGIC, 1, ROT_MAGIC_LEN, out) != ROT_MAGIC_LEN) {
        ok = 0;
    }
    if (ok && fwrite(iv, 1, ROT_IV_LEN, out) != ROT_IV_LEN) {
        ok = 0;
    }
    size_t n = 0;
    while (ok && (n = fread(ibuf, 1, ROT_CHUNK, in)) > 0) {
        int outl = 0;
        if (EVP_EncryptUpdate(ectx, obuf, &outl, ibuf, (int)n) != 1 ||
            fwrite(obuf, 1, (size_t)outl, out) != (size_t)outl) {
            ok = 0;
        }
    }
    if (ok && ferror(in)) {
        ok = 0;
    }
    if (ok) {
        int outl = 0;
        if (EVP_EncryptFinal_ex(ectx, obuf, &outl) != 1 ||
            fwrite(obuf, 1, (size_t)outl, out) != (size_t)outl) {
            ok = 0;
        }
    }
    if (ok && EVP_CIPHER_CTX_ctrl(ectx, EVP_CTRL_GCM_GET_TAG, ROT_TAG_LEN, tag) == 1 &&
        fwrite(tag, 1, ROT_TAG_LEN, out) == ROT_TAG_LEN && rot_sync(out) == 0) {
        rc = 0;
    }
    if (ectx) {
        EVP_CIPHER_CTX_free(ectx);
    }
    AIRY_FREE(ibuf);
    AIRY_FREE(obuf);
    return rot_close_pair(in, out, dst, rc);
}
#endif

/* ---- AES-256-GCM 流式解密（取证还原用） ---- */
#ifdef AIRY_HAS_OPENSSL
int rot_aes_unpack(const char *src, const char *dst)
{
    unsigned char key[ROT_KEY_LEN];
    if (rot_key_ready(key) != 0) {
        return -1;
    }
    FILE *in = fopen(src, "rb");
    if (!in) {
        return -1;
    }
#ifdef _WIN32
    _fseeki64(in, 0, SEEK_END);
    long long total = _ftelli64(in);
    _fseeki64(in, 0, SEEK_SET);
#else
    fseeko(in, 0, SEEK_END);
    off_t total = ftello(in);
    fseeko(in, 0, SEEK_SET);
#endif
    unsigned char magic[ROT_MAGIC_LEN];
    unsigned char iv[ROT_IV_LEN];
    unsigned char tag[ROT_TAG_LEN];
    int rc = -1;
    if (total < (long long)(ROT_MAGIC_LEN + ROT_IV_LEN + ROT_TAG_LEN) ||
        fread(magic, 1, ROT_MAGIC_LEN, in) != ROT_MAGIC_LEN ||
        fread(iv, 1, ROT_IV_LEN, in) != ROT_IV_LEN) {
        fclose(in);
        return -1;
    }
    long long ct = total - (ROT_MAGIC_LEN + ROT_IV_LEN + ROT_TAG_LEN);
#ifdef _WIN32
    _fseeki64(in, total - ROT_TAG_LEN, SEEK_SET);
#else
    fseeko(in, total - ROT_TAG_LEN, SEEK_SET);
#endif
    if (fread(tag, 1, ROT_TAG_LEN, in) != ROT_TAG_LEN) {
        fclose(in);
        return -1;
    }
#ifdef _WIN32
    _fseeki64(in, ROT_MAGIC_LEN + ROT_IV_LEN, SEEK_SET);
#else
    fseeko(in, ROT_MAGIC_LEN + ROT_IV_LEN, SEEK_SET);
#endif
    FILE *out = fopen(dst, "wb");
    unsigned char *ibuf = AIRY_MALLOC(ROT_CHUNK);
    unsigned char *obuf = AIRY_MALLOC(ROT_CHUNK + ROT_TAG_LEN);
    EVP_CIPHER_CTX *ectx = EVP_CIPHER_CTX_new();
    int ok = out && ibuf && obuf && ectx &&
             EVP_DecryptInit_ex(ectx, EVP_aes_256_gcm(), NULL, key, iv) == 1;
    while (ok && ct > 0) {
        size_t want = ct > ROT_CHUNK ? ROT_CHUNK : (size_t)ct;
        size_t got = fread(ibuf, 1, want, in);
        if (got != want) {
            ok = 0;
            break;
        }
        int outl = 0;
        if (EVP_DecryptUpdate(ectx, obuf, &outl, ibuf, (int)got) != 1 ||
            fwrite(obuf, 1, (size_t)outl, out) != (size_t)outl) {
            ok = 0;
        }
        ct -= (long long)got;
    }
    if (ok && EVP_CIPHER_CTX_ctrl(ectx, EVP_CTRL_GCM_SET_TAG, ROT_TAG_LEN, tag) == 1) {
        int outl = 0;
        if (EVP_DecryptFinal_ex(ectx, obuf, &outl) == 1 &&
            fwrite(obuf, 1, (size_t)outl, out) == (size_t)outl) {
            rc = 0;
        }
    }
    if (ectx) {
        EVP_CIPHER_CTX_free(ectx);
    }
    AIRY_FREE(ibuf);
    AIRY_FREE(obuf);
    return rot_close_pair(in, out, dst, rc);
}
#endif

/* ---- zstd 流式解压（取证还原用） ---- */
#ifdef AIRY_HAS_ZSTD
int rot_zstd_unpack(const char *src, const char *dst)
{
    FILE *in = NULL;
    FILE *out = NULL;
    if (rot_open_pair(src, dst, &in, &out) != 0) {
        return -1;
    }
    ZSTD_DCtx *dctx = ZSTD_createDCtx();
    void *ibuf = AIRY_MALLOC(ROT_CHUNK);
    void *obuf = AIRY_MALLOC(ROT_CHUNK);
    int rc = -1;
    int ok = dctx && ibuf && obuf;
    size_t n = 0;
    while (ok && (n = fread(ibuf, 1, ROT_CHUNK, in)) > 0) {
        ZSTD_inBuffer inb = {ibuf, n, 0};
        while (inb.pos < inb.size) {
            ZSTD_outBuffer outb = {obuf, ROT_CHUNK, 0};
            size_t r = ZSTD_decompressStream(dctx, &outb, &inb);
            if (ZSTD_isError(r) || fwrite(obuf, 1, outb.pos, out) != outb.pos) {
                ok = 0;
                break;
            }
        }
    }
    if (ok && !ferror(in) && rot_sync(out) == 0) {
        rc = 0;
    }
    if (dctx) {
        ZSTD_freeDCtx(dctx);
    }
    AIRY_FREE(ibuf);
    AIRY_FREE(obuf);
    return rot_close_pair(in, out, dst, rc);
}
#endif
