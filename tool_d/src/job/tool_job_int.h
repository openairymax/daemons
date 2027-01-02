/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file tool_job_int.h
 * @brief C-11 作业句柄内部契约：条目/存储布局与落盘域跨件声明。
 *
 * tool_job_store.c 负责条目分配、槽位、落盘与 wire 序列化；
 * tool_job.c 负责引用计数、后台线程与对外生命周期接口。
 */

#ifndef AIRY_TOOL_JOB_INT_H
#define AIRY_TOOL_JOB_INT_H

#include <stddef.h>
#include <stdio.h>

#include <cjson/cJSON.h>

#include "atomic_compat.h"
#include "cancel_token.h"
#include "platform_sync.h"
#include "tool_job.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TOOL_JOB_MAX_TIMEOUT 600
#define TOOL_JOB_ROOT_MAX 512

struct job_entry {
    tooljob_t *jobs;
    tool_job_info_t info;  /* info.agent_id 是审计主体：只进台账展示 */
    char *params;
    char *principal; /* 授权主体：仅本次执行（ACL/审批）使用，不落盘 */
    int cancel;      /* 协作取消：结果作废 */
    atomic_int refs; /* 槽表 + worker 各持一份；淘汰只减槽表引用 */
    int thread_done;
    int allow_dangerous; /* D-9：提交时声明的高危放行，透传给执行层 */
    airy_cancel_token_t cancel_token; /* O-1：取消即终止子进程 */
    airy_thread_t thread;
};

struct tooljob {
    airy_mtx_t lock;
    char root[TOOL_JOB_ROOT_MAX];
    tool_job_run_t run;
    void *ctx;
    int refs;        /* 1 持有者 + 每个运行中作业 */
    int stopping;
    int count;
    unsigned seq;
    struct job_entry *slots[TOOL_JOB_SLOTS];
};

char *job_dup(const char *s);
void job_release(struct job_entry *e);
struct job_entry *job_slot(tooljob_t *j);
void job_path(tooljob_t *j, const char *id, char *buf, size_t cap);
void job_save(tooljob_t *j, const tool_job_info_t *info);
int job_evict(tooljob_t *j);
void job_load(tooljob_t *j);
void job_id_make(tooljob_t *j, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_TOOL_JOB_INT_H */
