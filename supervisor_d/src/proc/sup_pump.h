// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sup_pump.h
 * @brief 输出泵的独立契约（A-5）：sup_ctx_t 内嵌 sup_pump_t，泵实现只依赖本头。
 *
 * 为什么单独成头：泵是全模块唯一不碰上下文其余字段的单元——它只要槽位号、
 * 写端和落盘路径。若让 out_pump.c 依赖 supervisor 私有头，私有装配面就多
 * 一个依赖者（G13 扇入棘轮：私有头 load 只降不升），任何内部结构调整都会
 * 把泵一起拖进重建与评审范围。把契约切出来，泵就成了可整件替换的部件：
 * 换实现只动这一个头与 out_pump.c，核心派生域不受影响。
 *
 * 判据（两端同源）：首个字节到达才创建 <name>.out；AIRY_PREOPEN_OUT=1 回退
 * 旧预开行为（排障/兼容）。机制按平台分派：POSIX pipe+poll，Windows
 * CreatePipe+等待多对象，差异只在本头的类型域。
 */

#ifndef AIRY_SUP_PUMP_H
#define AIRY_SUP_PUMP_H

#include <stdio.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 容量上限（daemon 总数 0.1.9 整编后为 15，上限留 16）：槽位按 procs 下标
 * 固定，泵与派生域共用同一上限，避免两边各自定义后悄悄分叉。 */
#define SUP_MAX_DAEMONS 16
#define SUP_PATH_MAX 512

#ifdef _WIN32
typedef struct sup_pump {
    HANDLE rd[SUP_MAX_DAEMONS];              /* 读端，NULL = 空槽 */
    char out[SUP_MAX_DAEMONS][SUP_PATH_MAX]; /* 惰性 fopen 目标路径 */
    FILE *fp[SUP_MAX_DAEMONS];               /* NULL = 尚未收到字节 */
    HANDLE wake;                             /* 自动重置事件：新槽/收摊唤醒 */
    HANDLE tid;
    CRITICAL_SECTION lock;
    int running;
    int stop;
} sup_pump_t;
#else
typedef struct sup_pump {
    int rfd[SUP_MAX_DAEMONS];                /* 读端，-1 = 空槽 */
    char out[SUP_MAX_DAEMONS][SUP_PATH_MAX]; /* 惰性 fopen 目标路径 */
    FILE *fp[SUP_MAX_DAEMONS];               /* NULL = 尚未收到字节 */
    int wake[2];                             /* 唤醒管道：写端触发 poll 重扫 */
    pthread_t tid;
    pthread_mutex_t lock;
    int running;
    int stop;
} sup_pump_t;
#endif

int sup_pump_start(sup_pump_t *pm);
void sup_pump_stop(sup_pump_t *pm);
#ifdef _WIN32
int sup_pump_add(sup_pump_t *pm, int slot, HANDLE rd, const char *out);
#else
int sup_pump_add(sup_pump_t *pm, int slot, int rfd, const char *out);
#endif

/* AIRY_PREOPEN_OUT=1：回退预开（A-5 反例注入与排障都用它）。 */
int sup_preopen_env(void);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_SUP_PUMP_H */
