// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file supervisor_d_internal.h
 * @brief supervisor_d 装配域唯一私有头（gen5 五件套⑤，0.1.18 §12.13 B13）。
 *
 * 域切分：decl（期望态声明解析）/ admit（派生前的内存准入）/ proc
 * （进程域：spawn/reap/退避/假死探测/收摊）/ ctrl（控制域：UDS/TCP +
 * 极简 JSON-RPC）/ net（网络机制域：sock 可达性探测 + Windows TCP 端点
 * 装配权威，域私有头随域下潜 net/sup_net.h）。全户共享契约
 * （sup_ctx/sup_proc、状态机、容量常量与全部跨域函数声明）单点在本
 * 头；net 对外契约经本头消费，域依赖单向 decl/admit/proc/ctrl/net →
 * 契约。装配域（svc.c 生命周期 + main.c 壳）经本头持有全户契约。仅限
 * supervisor_d 编译单元。
 *
 * 期望态 = 画像 launch 声明（$AIRY_HOME/config/profile.env 的
 * AIRYRT_LAUNCH_CORE / AIRYRT_LAUNCH_AUX / AIRYRT_LAUNCH_ARGS_<NAME> /
 * AIRYRT_LAUNCH_BIN_<NAME> / AIRYRT_LAUNCH_EP_<NAME> /
 * AIRYRT_LAUNCH_KEEPENV_<NAME> / AIRYRT_LAUNCH_MEM_<NAME>），
 * 实际态 = 子进程集 + sock 可达性；supervisor_d 周期比对并拉齐：
 * CORE 死而自动复活（指数退避，超限 failed 显式告警），AUX 仅经
 * supervisor.activate 按需拉起。收摊经 supervisor.shutdown 统一收割。
 *
 * V13.5 硬约束：本 target 零项目内库链接（cmake/link-whitelist.txt 中允许集为
 * 空，linkgate 构建期 fail-closed）——UDS/TCP、进程原语、JSON 字段提取、
 * 日志全部自持，禁止引入 airy_common/svc_common/atoms/commons。
 * 函数名 ≤ 20 字节（工程规范）。
 */

#ifndef AIRY_SUPERVISOR_D_INTERNAL_H
#define AIRY_SUPERVISOR_D_INTERNAL_H

#include "proc/sup_proc.h" /* 共享类型与派生/准入/计时/日志契约 */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- decl.c：期望态声明解析（画像 launch 段 = 期望态 SSoT） ---- */
int sup_decl_load(sup_ctx_t *ctx);
int sup_decl_defaults(sup_ctx_t *ctx);
int sup_proc_find(const sup_ctx_t *ctx, const char *name);
void ensure_dirs(const sup_ctx_t *ctx);

/* ---- svc.c：端到端就绪（依赖 = CORE 子进程端点可达，状态机 RUNNING） ---- */
typedef struct sup_ready {
    int core_total;
    int core_ready;
} sup_ready_t;

const char *sup_state_str(sup_state_t st);
sup_ready_t sup_ready_core(const sup_ctx_t *ctx);
void sup_ready_tick(sup_ctx_t *ctx);

/* ---- proc.c：reap / 退避 / 假死探测 / 收摊 ---- */
void sup_proc_reap(sup_ctx_t *ctx);
long long sup_backoff_ms(const sup_ctx_t *ctx, const sup_proc_t *p);
void sup_reconcile(sup_ctx_t *ctx);
long long sup_next_wake_ms(const sup_ctx_t *ctx);
void sup_shutdown_all(sup_ctx_t *ctx);
void sup_health_tick(sup_ctx_t *ctx, sup_proc_t *p);

/* 输出泵（A-5）的契约在 proc/sup_pump.h：泵只接 sup_pump_t*，装配点按
 * &ctx->pump 传参，私有头因此不多出一个职责边界。 */

/* ---- net 域：端点机制件自持接口（跨平台裁剪 + WSA/TCP 装配权威） ---- */
#include "net/sup_net.h"

/* ---- ctrl.c：控制口（UDS/TCP + 极简 JSON-RPC + CLI 客户端） ---- */
int sup_ctrl_listen(const sup_ctx_t *ctx);
void sup_ctrl_close(int fd);
void sup_ctrl_serve(sup_ctx_t *ctx, int listen_fd, int timeout_ms);
int sup_json_field(const char *json, const char *key, char *out, size_t out_sz);
long long sup_json_num(const char *json, const char *key, long long dflt);
int sup_ctrl_client(sup_ctx_t *ctx, int argc, char **argv);

/* ---- proc.c 提供给 ctrl/main 的拉起决策 ---- */
int sup_activate(sup_ctx_t *ctx, const char *name);

/* ---- svc.c：常驻生命周期（prepare/step/clear，自持零依赖） ---- */
int sup_svc_prepare(sup_ctx_t *ctx, int *lfd_out);
int sup_svc_step(sup_ctx_t *ctx, int lfd);
void sup_svc_clear(sup_ctx_t *ctx, int lfd);

/* ---- proc.c：pid 文件防重复启动（唯一启动路径判据） ---- */
int sup_pidfile_write(const sup_ctx_t *ctx);
void sup_pidfile_clear(const sup_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_SUPERVISOR_D_INTERNAL_H */
