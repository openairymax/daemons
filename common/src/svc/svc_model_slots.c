// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file svc_model_slots.c
 * @brief model.yaml 三角色槽位读写域：角色表、YAML/env 解析与原子落盘。
 *
 * 2026-12-16 G24 域拆分自 svc_model_defaults.c（779 行 → 两 TU），共享
 * 契约见 svc_model_int.h。本文件只承载槽位状态与 config/model.yaml 的
 * slots: 段改写，不持有默认模型扫描机制。
 */

#include "svc_model_defaults.h"
#include "svc_model_int.h"

#include "error.h"
#include "io.h"
#include "airy_memory_inline.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 槽位表：角色名 / 废弃 think 键 / 新 env / 废弃 env 一一对齐，三处索引
 * 共用 SVC_SLOT_*，避免角色顺序在不同来源之间漂移。 */
static const char *const k_slot_name[SVC_SLOT_N] = { "t2", "t1f", "t1p" };
static const char *const k_slot_legacy[SVC_SLOT_N] = { "think2_slow_model", "think1_fast_model",
                                                       "think1_prof_model" };
static const char *const k_slot_env[SVC_SLOT_N] = { "AIRY_MODEL_T2", "AIRY_MODEL_T1F",
                                                    "AIRY_MODEL_T1P" };
static const char *const k_slot_env_old[SVC_SLOT_N] = { "AIRY_THINK2_SLOW_MODEL",
                                                        "AIRY_THINK1_FAST_MODEL",
                                                        "AIRY_THINK1_PROF_MODEL" };

const char *svc_slot_name(unsigned role)
{
    return role < SVC_SLOT_N ? k_slot_name[role] : NULL;
}

char *svc_slot_buf(svc_model_slots_t *slots, unsigned role)
{
    if (!slots)
        return NULL;
    switch (role) {
    case SVC_SLOT_T2:
        return slots->t2;
    case SVC_SLOT_T1F:
        return slots->t1f;
    case SVC_SLOT_T1P:
        return slots->t1p;
    default:
        return NULL;
    }
}

const char *svc_slot_get(const svc_model_slots_t *slots, unsigned role)
{
    if (!slots || role >= SVC_SLOT_N)
        return NULL;
    return role == SVC_SLOT_T2 ? slots->t2 : role == SVC_SLOT_T1F ? slots->t1f : slots->t1p;
}

int svc_slot_fill(struct yaml_node *root, svc_model_slots_t *out)
{
    if (!out)
        return AIRY_ERR_INVALID_PARAM;
    if (!root || root->type != YAML_NODE_MAPPING)
        return 0;

    struct yaml_node *think = yaml_get(root, "think");
    struct yaml_node *slots = yaml_get(root, "slots");
    if (think && think->type == YAML_NODE_MAPPING) {
        int b = svc_yaml_bool(yaml_as_string(yaml_get(think, "enabled"), NULL));
        if (b >= 0)
            out->enabled = b;
        long t = strtol(yaml_as_string(yaml_get(think, "timeout_ms"), "0"), NULL, 10);
        if (t > 0)
            out->timeout_ms = (uint32_t)t;
    }

    for (unsigned i = 0; i < SVC_SLOT_N; ++i) {
        char *dst = svc_slot_buf(out, i);
        const char *v = slots ? yaml_as_string(yaml_get(slots, k_slot_name[i]), NULL) : NULL;
        if (v && v[0]) {
            AIRY_STRNCPY_TERM(dst, v, SVC_MODEL_ID_MAX);
            continue;
        }
        const char *lv = think ? yaml_as_string(yaml_get(think, k_slot_legacy[i]), NULL) : NULL;
        if (lv && lv[0]) {
            AIRY_STRNCPY_TERM(dst, lv, SVC_MODEL_ID_MAX);
            out->legacy_mask |= 1u << i;
        }
    }
    return 0;
}

int svc_slot_load(const char *path, svc_model_slots_t *out)
{
    if (!path || !out)
        return AIRY_ERR_INVALID_PARAM;

    yaml_document_t *doc = svc_yaml_open(path);
    if (!doc)
        return AIRY_ERR_IO;
    int rc = svc_slot_fill(yaml_root(doc), out);
    yaml_destroy(doc);
    return rc;
}

int svc_slot_env(unsigned role, char *buf, size_t cap, int *legacy)
{
    if (role >= SVC_SLOT_N || !buf || cap == 0)
        return 0;
    if (legacy)
        *legacy = 0;

    const char *old = getenv(k_slot_env_old[role]);
    const char *v = getenv(k_slot_env[role]);
    int leg = (old && old[0]) ? 1 : 0;
    if (!v || !v[0])
        v = old;
    if (!v || !v[0]) {
        buf[0] = '\0';
        return 0;
    }
    AIRY_STRNCPY_TERM(buf, v, cap);
    if (legacy)
        *legacy = leg;
    return 1;
}

int svc_slot_resolve(const char *path, svc_model_slots_t *out)
{
    if (!out)
        return AIRY_ERR_INVALID_PARAM;

    int rc = 0;
    if (path && path[0])
        rc = svc_slot_load(path, out);

    for (unsigned i = 0; i < SVC_SLOT_N; ++i) {
        char v[SVC_MODEL_ID_MAX];
        int leg = 0;
        if (!svc_slot_env(i, v, sizeof(v), &leg))
            continue;
        AIRY_STRNCPY_TERM(svc_slot_buf(out, i), v, SVC_MODEL_ID_MAX);
        if (leg)
            out->legacy_mask |= 1u << i;
    }
    return rc;
}

/* 槽位写入（C-19）：只重写顶层 slots: 块中的 t2/t1f/t1p 三行，其余字节
 * 原样保留（注释/顺序/他段不受影响）；缺键在块内就地补齐，整块缺失则
 * 追加。走临时文件 + rename 原子替换，监视线程不会读到半截配置。 */
#define SVC_SLOT_FMAX (512u * 1024u)

static int slot_put(char *o, size_t cap, size_t *off, const char *s, size_t n)
{
    if (*off + n + 1 > cap)
        return AIRY_ERR_IO;
    __builtin_memcpy(o + *off, s, n);
    *off += n;
    o[*off] = '\0';
    return 0;
}

static int slot_key_at(const char *p, const char *e)
{
    for (unsigned i = 0; i < SVC_SLOT_N; ++i) {
        size_t kl = strlen(k_slot_name[i]);
        if ((size_t)(e - p) < kl + 1 || strncmp(p, k_slot_name[i], kl) != 0 || p[kl] != ':')
            continue;
        char nx = (size_t)(e - p) > kl + 1 ? p[kl + 1] : '\0';
        if (nx == '\0' || nx == ' ' || nx == '\t' || nx == '\r')
            return (int)i;
    }
    return -1;
}

static int slot_line(char *o, size_t cap, size_t *off, unsigned role, const char *val)
{
    char buf[SVC_MODEL_ID_MAX + 32];
    int n = snprintf(buf, sizeof(buf), "  %s: \"%s\"\n", k_slot_name[role], val ? val : "");
    if (n <= 0 || (size_t)n >= sizeof(buf))
        return AIRY_ERR_IO;
    return slot_put(o, cap, off, buf, (size_t)n);
}

static int slot_pad(char *o, size_t cap, size_t *off, unsigned done,
                    const svc_model_slots_t *slots)
{
    for (unsigned i = 0; i < SVC_SLOT_N; ++i) {
        if (done & (1u << i))
            continue;
        int rc = slot_line(o, cap, off, i, svc_slot_get(slots, i));
        if (rc != 0)
            return rc;
    }
    return 0;
}

/* 段头判定：顶层 "slots:" 行（可带注释尾随）。 */
static int slot_is_head(const char *q, size_t trim)
{
    return trim >= 6 && strncmp(q, "slots:", 6) == 0 &&
           (trim == 6 || q[6] == ' ' || q[6] == '\t');
}

/* 重写游标：输出缓冲、已完成槽位与只读输入。 */
typedef struct {
    char *out;
    size_t cap;
    size_t off;
    const svc_model_slots_t *slots;
    unsigned done;
} slot_w_t;

/* 段切换：进入 slots: 段；遇到新的顶层键时补齐剩余槽位并退出该段。 */
static int slot_section(slot_w_t *w, const char *q, size_t trim, int top, int *in_slots,
                        int *found)
{
    if (!top)
        return 0;
    if (slot_is_head(q, trim)) {
        *in_slots = 1;
        *found = 1;
        return 0;
    }
    if (*in_slots && trim > 0) {
        if (slot_pad(w->out, w->cap, &w->off, w->done, w->slots) != 0)
            return -1;
        *in_slots = 0;
    }
    return 0;
}

/* 单行重写：段内命中槽位键则就地替换值，其余行原样搬运。 */
static int slot_walk_line(slot_w_t *w, const char *p, const char *le, const char *next,
                          int *in_slots, int *found)
{
    const char *q = p;
    while (q < le && (*q == ' ' || *q == '\t'))
        q++;
    size_t trim = (size_t)(le - q);
    if (trim > 0 && q[trim - 1] == '\r')
        trim--;
    int top = (q == p);

    if (slot_section(w, q, trim, top, in_slots, found) != 0)
        return -1;
    if (*in_slots && !top) {
        int role = slot_key_at(q, q + trim);
        if (role >= 0) {
            unsigned r = (unsigned)role;
            if (slot_line(w->out, w->cap, &w->off, r, svc_slot_get(w->slots, r)) != 0)
                return -1;
            w->done |= 1u << r;
            return 0;
        }
    }
    return slot_put(w->out, w->cap, &w->off, p, (size_t)(next - p));
}

/* 行切分：返回下一行起点，le 回填本行结束（不含换行）。 */
static const char *slot_next_line(const char *p, const char *end, const char **le)
{
    const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
    *le = nl ? nl : end;
    return nl ? nl + 1 : end;
}

/* 收尾：补齐段尾槽位；全文没有 slots 段时在末尾追加一整段。 */
static int slot_finish(slot_w_t *w, int in_slots, int found)
{
    if (in_slots && slot_pad(w->out, w->cap, &w->off, w->done, w->slots) != 0)
        return -1;
    if (found)
        return 0;
    if (w->off > 0 && w->out[w->off - 1] != '\n' &&
        slot_put(w->out, w->cap, &w->off, "\n", 1) != 0)
        return -1;
    if (slot_put(w->out, w->cap, &w->off, "slots:\n", 7) != 0)
        return -1;
    return slot_pad(w->out, w->cap, &w->off, 0, w->slots);
}

int svc_slot_save(const char *path, const svc_model_slots_t *slots)
{
    if (!path || !path[0] || !slots)
        return AIRY_ERR_INVALID_PARAM;

    char *src = NULL;
    size_t n = 0;
    int rc = airy_io_read_file(path, &src, &n);
    if (rc != 0) {
        /* 目标可缺席：$AIRY_CONFIG_DIR/model.yaml 首次写入时按空文件起，
         * 只落 slots 段，其余配置仍由主配置提供。 */
        AIRY_FREE(src);
        src = NULL;
        n = 0;
    }
    if (n > SVC_SLOT_FMAX) {
        AIRY_FREE(src);
        return AIRY_ERR_IO;
    }

    size_t cap = n + 512;
    char *out = (char *)AIRY_MALLOC(cap);
    if (!out) {
        AIRY_FREE(src);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    out[0] = '\0';

    slot_w_t w = {out, cap, 0, slots, 0};
    int in_slots = 0;
    int found = 0;
    const char *p = src;
    const char *end = src + n;

    while (p < end) {
        const char *le = NULL;
        const char *next = slot_next_line(p, end, &le);
        if (slot_walk_line(&w, p, le, next, &in_slots, &found) != 0)
            goto fail;
        p = next;
    }

    if (slot_finish(&w, in_slots, found) != 0)
        goto fail;

    rc = airy_io_write_file(path, out, w.off);
    AIRY_FREE(out);
    AIRY_FREE(src);
    return rc == 0 ? 0 : AIRY_ERR_IO;

fail:
    AIRY_FREE(out);
    AIRY_FREE(src);
    return AIRY_ERR_IO;
}
