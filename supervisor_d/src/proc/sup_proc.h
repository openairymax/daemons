// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sup_proc.h
 * @brief 进程域共享契约：上下文类型、容量/默认参数与跨件入口（派生/准入/计时/日志）。
 *
 * 为什么单独成头（G13 load ≤ 5）：supervisor_d_internal.h 是装配域聚合头，
 * 其 src 面扇入已在水位基线（6）。派生域拆出 proc_spawn.c 后若再直接包含
 * 聚合头，会把扇入推至 7 触发棘轮阻断；本头把派生域真正需要的类型与
 * 跨件入口收成自持契约，聚合头经本头转出（扇入不变），proc_spawn.c 只解
 * 本头——与 proc/sup_pump.h、net/sup_net.h 的机制件自持接口同一纪律。
 */

#ifndef AIRY_SUP_PROC_H
#define AIRY_SUP_PROC_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h> /* FILE（A-5 输出泵槽位持有落盘句柄） */

#include "proc/sup_pump.h" /* 输出泵契约：SUP_MAX_DAEMONS / SUP_PATH_MAX / sup_pump_t */

#ifdef _WIN32
#include <windows.h>
typedef HANDLE sup_pid_t;
#define SUP_PID_INVALID INVALID_HANDLE_VALUE
#else
#include <pthread.h>
#include <sys/types.h>
typedef pid_t sup_pid_t;
#define SUP_PID_INVALID (-1)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 容量上限（daemon 总数 0.1.9 整编后为 15，上限留 16） ----
 * SUP_MAX_DAEMONS / SUP_PATH_MAX 由输出泵契约头持有（派生域与泵共用同一
 * 取值，两处各定义必然分叉），此处不再重复。 */
#define SUP_NAME_MAX 32
#define SUP_ARGS_MAX 512
#define SUP_ENV_MAX 128

/* ---- 默认参数（env 可覆盖：AIRYRT_SUP_TICK_MS / _BACKOFF_BASE_MS /
 *       _BACKOFF_MAX_MS / _MAX_ATTEMPTS / _LIVENESS_TICKS / _ADMIT_RETRY_MS） ---- */
#define SUP_DEFAULT_TICK_MS 5000
#define SUP_DEFAULT_BACKOFF_BASE_MS 1000
#define SUP_DEFAULT_BACKOFF_MAX_MS 30000
#define SUP_DEFAULT_MAX_ATTEMPTS 5
#define SUP_DEFAULT_LIVENESS_TICKS 3
#define SUP_DEFAULT_READY_MS 15000
#define SUP_DEFAULT_ADMIT_RETRY_MS 30000
#define SUP_TERM_GRACE_MS 5000

/* ---- 角色：CORE = 画像常驻集（死自动复活）；AUX = 按需集（activate 拉起） ---- */
typedef enum sup_role { SUP_ROLE_CORE = 0, SUP_ROLE_AUX = 1 } sup_role_t;

/* ---- 状态机：STOPPED→STARTING→RUNNING；死后 BACKOFF；连败超限 FAILED；
 *      装不下时 WAIT（不计连败，等内存回来再派生） ---- */
typedef enum sup_state {
    SUP_ST_STOPPED = 0,
    SUP_ST_STARTING = 1,
    SUP_ST_RUNNING = 2,
    SUP_ST_BACKOFF = 3,
    SUP_ST_FAILED = 4,
    SUP_ST_WAIT = 5
} sup_state_t;

/* ---- 派生结果：OK 已派生；FAIL 派生失败（计入连败）；DEFER 装不下，等内存 ---- */
typedef enum sup_spawn {
    SUP_SPAWN_OK = 0,
    SUP_SPAWN_FAIL = -1,
    SUP_SPAWN_DEFER = 1
} sup_spawn_t;

typedef struct sup_proc {
    char name[SUP_NAME_MAX];  /* "notify_d" */
    char bin[SUP_PATH_MAX];   /* $AIRY_HOME/bin/notify_d */
    char sock[SUP_PATH_MAX];  /* UDS 路径 / "host:port" / "tcp:<port>"（外部进程回环探活） */
    char args[SUP_ARGS_MAX];  /* 声明注入 argv（如 llm_d --manager <cfg>），空串无参 */
    char keepenv[SUP_ENV_MAX]; /* 保留继承的动态链接器变量白名单，空串=全清洗 */
    sup_role_t role;
    sup_state_t state;
    sup_pid_t pid;
    int fail_count;         /* 连续失败次数（RUNNING 稳定后归零由 next 复活清零） */
    long long next_ms;      /* BACKOFF 最早可重启时刻（monotonic ms） */
    int dead_ticks;         /* sock 不可达连续计数（假死判定） */
    long long ready_ms;     /* 启动宽限（毫秒），0 = 用全局缺省 */
    long long ready_until;  /* 宽限截止（monotonic ms），0 = 无宽限 */
    long long need;         /* 常驻内存声明（字节），0 = 未声明、派生不设门槛 */
    char last_death[128];   /* 最近死因（收割时记录，V13.1 日志判据） */
} sup_proc_t;

typedef struct sup_ctx {
    sup_proc_t procs[SUP_MAX_DAEMONS];
    int count;
    char airy_home[SUP_PATH_MAX];
    char runtime_dir[SUP_PATH_MAX];
    char log_dir[SUP_PATH_MAX];
    char ctrl_ep[SUP_PATH_MAX]; /* POSIX: supervisor.sock 路径；WIN: 127.0.0.1:<AIRY_PORT_SUPERVISOR_D> */
    uint64_t ctrl_dev;          /* 0.1.21 手册 D：ctrl_ep 绑定时的节点身份 */
    uint64_t ctrl_ino;
    int ctrl_ident;             /* 身份记录成功标记；0 时按旧行为删除 */
    long tick_ms;
    long backoff_base_ms;
    long backoff_max_ms;
    int max_attempts;
    int liveness_ticks;
    long long startup_grace_ms; /* 全局启动宽限：探活未就绪不判假死的时长 */
    long admit_retry_ms;        /* WAIT 态重判周期：装不下的进程多久再问一次 */
    int shutdown;               /* 1 = supervisor.shutdown 已受理 */
    int no_respawn;             /* A-9：AIRY_SUPERVISOR_NO_RESPAWN=1 关自动重建 */
    int ready_said;             /* 就绪边沿已记账（防每拍刷屏） */
    int unready_said;           /* 未就绪缺口已记账（同上） */
    long long ready_deadline;   /* 启动宽限截止：此前不就绪不告警 */
    sup_pump_t pump;            /* A-5 输出泵（两端同判据，机制按平台分派） */
} sup_ctx_t;

/* ---- admit.c：派生前的内存准入（判定由 airy-rt-cap admit 单点给出） ----
 * 返回 1 = 放行（fit/unknown/未声明），0 = 此刻装不下（refuse，short_out 给出
 * 缺口字节），-1 = 本机无判定（工具缺失或输出不可解析，放行并告警）。 */
long sup_admit_room(const sup_proc_t *p, long long *short_out);

/* ---- proc.c：单调毫秒计时与日志（派生域消费） ---- */
long long sup_now_ms(void);
void sup_log(const char *level, const char *fmt, ...);

/* ---- proc_spawn.c：派生（含准入判定、输出路由、环境隔离） ---- */
int sup_proc_spawn(sup_ctx_t *ctx, sup_proc_t *p);
#ifndef _WIN32
/* 派生受管进程前的环境隔离（隔离格；子进程分支调用） */
void sup_env_scrub(const sup_proc_t *p);
#else
/* svc.c 启动时初始化 Job Object（防孤儿：supervisor 死则整组回收） */
int sup_proc_job_init(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* AIRY_SUP_PROC_H */
