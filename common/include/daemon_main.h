/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_main.h
 * @brief Daemon 引导机制层：启动策略包类型 + 入口收敛宏。
 *
 * 符号声明宏（DAEMON_DECLARE_COMMON 等）见 daemon_declare.h，本头纳入。
 *
 * P0.18.1: eliminates duplicated boilerplate across the daemon main.c
 * files (about 5,956 -> about 1,500 lines).
 *
 * 0.1.19 §79（机制/策略分界定稿）:
 * - main() 装配骨架收敛为机制函数 daemon_boot()（实现:
 *   src/daemon/daemon_boot.c）；各户 main.c 只保留策略面——
 *   DAEMON_DECLARE_COMMON 符号声明 + daemon_boot_t 策略包填充。
 * - 装配细节（参数解析/信号注册/套接字创建/事件驱动引导/标准清理链）
 *   为机制，实现随 daemon_boot.c 私有；本头只暴露策略包类型与
 *   per-daemon 符号生成宏。
 *
 * @see ARCHITECTURAL_PRINCIPLES.md E-3~E-6
 */

#ifndef AIRY_RT_DAEMON_MAIN_H
#define AIRY_RT_DAEMON_MAIN_H

#include "daemon_bootstrap_sd.h"
#include "daemon_cfg_file.h"
#include "daemon_event_driver.h"
#include "daemon_platform_ext.h"
#include "jsonrpc_helpers.h"
#include "logging.h"
#include "method_dispatcher.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <cjson_helpers.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if AIRY_PLATFORM_POSIX
#include <poll.h>
#include <unistd.h>
#endif

#include "daemon_declare.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Table-driven method registration (mechanism, complements the
 *        generated main.c of daemon_gen.py).
 *
 * Hand-written if-else registration chains are the last manual boilerplate
 * left in daemon mains. The generated main.c declares a static
 * daemon_method_entry_t table (manifest-driven SSoT) and registers the
 * whole table in one call, keeping the entry file within its line budget
 * regardless of method count.
 */
typedef struct {
    const char *name;
    method_fn handler;
} daemon_method_entry_t;

/**
 * @brief X-macro entry expander for the manifest-derived method list.
 *
 * The generated svc_<d>.h owns the SVC_<D>_METHODS(X) list (single source
 * of truth, derived from .manifest rpc.methods); main.c expands it into the
 * daemon_method_entry_t table. This keeps the entry file within its line
 * budget regardless of method count.
 */
#define DAEMON_METHOD_ENTRY(name, fn) { (name), (fn) },

/* ops 引导条目：词表 ipc/llm/tool（daemon_gen.py OPS_VOCAB），init 正序、
 * cleanup 逆序由 daemon_boot 机制序执行。 */
typedef struct {
    airy_err_t (*init)(const char *daemon);
    void (*cleanup)(void);
} daemon_op_t;

/**
 * @brief 启动策略包：daemon_gen.py render_main 生成的 per-daemon 策略面。
 *
 * 符号面字段引用 DAEMON_DECLARE_COMMON 在各户 main.c 展开的 static
 * 符号地址；策略面字段承载 .manifest 派生的户间差异（端点/事件池/
 * ops 集/cupolas 模式/svc 钩子/方法表）。装配序、错误路径与清理链
 * 为机制，收敛在 daemon_boot()。
 */
typedef struct {
    const char *daemon;     /* 进程/SD 引导名（如 "monit_d"） */
    const char *cname;      /* 服务名（日志与 namespace 文案，如 "monitor"） */
    const char *env_debug;  /* 调试日志开关环境变量名 */
    const char *sd_type;    /* 服务发现类型 */
    const char *tags;       /* 服务发现标签 */
    int method_total;       /* 注册方法数日志（含协议保留 shutdown） */
    /* DAEMON_DECLARE_COMMON 符号面（main.c 内 static，地址传入） */
    airy_mtx_t *running_lock;
    volatile sig_atomic_t *running; /* 停止标志；信号可能在事件驱动就绪前到达 */
    void (*signal_handler)(int);
    void (*log_toggle)(int);
    void (*print_usage)(const char *);
    daemon_on_client_cb on_client;
    method_dispatcher_t **dispatcher;
    daemon_event_driver_t **event_driver;
    daemon_bootstrap_sd_t **bsd;
    /* 事件池策略（.manifest rpc.pool） */
    int pool_max_events;
    int pool_min;
    int pool_max;
    int pool_queue;
    int concurrent_clients;
    /* ops 引导集（词表 ipc/llm/tool；空集置 NULL/0） */
    const daemon_op_t *ops;
    size_t ops_count;
    /* 安全穹顶引导策略（0.1.19 §254b：机制核不感知穹顶实现，
     * 策略单元经函数指针单向接线：pep/full init 与 cleanup） */
    airy_err_t (*sec_init)(const char *daemon);
    void (*sec_cleanup)(void);
    /* svc 策略钩子（实现: 各户 src/svc.c） */
    int (*svc_prepare)(const char *config_path);
    void (*svc_endpoint)(daemon_endpoint_t *ep, int cmdline_tcp);
    int (*svc_activate)(daemon_event_driver_t *driver, daemon_bootstrap_sd_t *bsd);
    int (*svc_attach)(void *dispatcher);
    void (*svc_teardown)(void);
    void (*svc_destroy)(void);
    /* 方法表（SVC_<D>_METHODS 展开，含协议保留 shutdown） */
    const daemon_method_entry_t *methods;
    size_t method_count;
} daemon_boot_t;

/**
 * @brief 入口接线模板：svc 六钩子与两张静态表的恒定连线（SSoT）。
 *
 * 钩子名十二户恒定（DAEMON_DECLARE_COMMON 约定面），唯 ops 表、方法表
 * 与穹顶模式随户异；以模板宏收敛生成户 main.c 的横向接线副本
 * （0.1.19 §79），装配机制仍整体在 daemon_boot()。
 *
 * 形参顺序（ops_, methods_, activate_, attach_, teardown_, sec_init_,
 * sec_cleanup_）：两张静态表在前，三枚可缺省钩子策略居中。activate_/
 * attach_/teardown_ 为对应钩子策略：有策略的户传 svc_activate/
 * svc_attach/svc_teardown（src/svc.c），无策略户传机制层
 * svc_activate_noop/svc_attach_noop/svc_teardown_noop 缺省（0.1.19
 * §80，svc.c 不再逐户维护空桩）。
 * sec_init_/sec_cleanup_ 为安全穹顶策略单元接线（§254b）：机制核经
 * 指针单向调用，不感知实现。
 */
#define DAEMON_BOOT_WIRE(ops_, methods_, activate_, attach_, teardown_,         \
                         sec_init_, sec_cleanup_)                              \
    .ops = (ops_), .ops_count = sizeof(ops_) / sizeof((ops_)[0]),              \
    .sec_init = (sec_init_), .sec_cleanup = (sec_cleanup_),                    \
    .svc_prepare = svc_prepare, .svc_endpoint = svc_endpoint,                  \
    .svc_activate = (activate_), .svc_attach = (attach_),                      \
    .svc_teardown = (teardown_), .svc_destroy = svc_destroy,                   \
    .methods = (methods_),                                                     \
    .method_count = sizeof(methods_) / sizeof((methods_)[0])

/**
 * @brief 策略包字段填充模板：daemon_boot_t 符号面 + 事件池 + 并发位的
 *        恒定字段序列（SSoT）。
 *
 * 字段名与 daemon_boot_t 布局逐户恒定，唯 .manifest 派生值随户异。以
 * 模板宏收敛生成户 main.c 的纵向字段副本（0.1.19 §294）：逐字展开 18
 * 行字段初始化器曾致 a2a_d/channel_d/market_d/mem_d 四户生成产物出现
 * 10 行克隆窗（G26 全树最大残留簇）。收敛后各户 main.c 仅传策略值，
 * 字段序列零漂移。
 *
 * daemon_ 传裸 token（如 a2a_d）：#daemon_ 串化为 "a2a_d"，##daemon_ 拼接
 * per-daemon 符号名（DAEMON_DECLARE_COMMON 约定面）。形参名尾带下划线以
 * 避开 daemon_boot_t 成员 .daemon 的宏遮蔽（否则 .daemon 被替换为
 * .<户名> 致编译期无名成员）。concurrent_ 传 0/1 显式给出，与旧条件发射
 * 等价（未列成员由 C 零初始化为 0）。字符串参数由调用点给出（env_debug
 * 为全大写，无法由 #daemon_ 派生）。末字段尾带逗号，承接紧随其后的
 * DAEMON_BOOT_WIRE 片段（生成器两宏并置、不再补逗号）。
 */
#define DAEMON_BOOT_FILL(daemon_, cname_, env_debug_, sd_type_, tags_,         \
                         method_total_, pool_max_events_, pool_min_,           \
                         pool_max_, pool_queue_, concurrent_)                  \
    .daemon = #daemon_,                                                        \
    .cname = (cname_),                                                         \
    .env_debug = (env_debug_),                                                 \
    .sd_type = (sd_type_),                                                     \
    .tags = (tags_),                                                           \
    .method_total = (method_total_),                                           \
    .running_lock = &g_running_lock_##daemon_,                                 \
    .running = &g_running_##daemon_,                                           \
    .signal_handler = signal_handler_##daemon_,                                \
    .log_toggle = svc_log_toggle_handler_##daemon_,                            \
    .print_usage = print_usage_##daemon_,                                      \
    .on_client = daemon_on_client_##daemon_,                                   \
    .dispatcher = &g_dispatcher_##daemon_,                                     \
    .event_driver = &g_event_driver_##daemon_,                                 \
    .bsd = &g_bsd_##daemon_,                                                   \
    .pool_max_events = (pool_max_events_),                                     \
    .pool_min = (pool_min_),                                                   \
    .pool_max = (pool_max_),                                                   \
    .pool_queue = (pool_queue_),                                               \
    .concurrent_clients = (concurrent_),

/**
 * @brief 生成户入口收敛宏：shutdown 方法 + 方法表 + main() 恒定骨架
 *        （0.1.19 W9）。
 *
 * 生成户 main.c 曾逐户展开 DAEMON_DECLARE_SHUTDOWN_METHOD + 方法表 +
 * main() 三段（12 户 × 18 行同构副本）。三段机制面完全同构，唯
 * .manifest 派生值与钩子策略随户异；本宏一次展开收敛，产物只剩策略
 * 实参。ops 表条目数随户异，仍由调用点在宏前独立声明为 SVC_OPS。
 *
 * 形参 upper_ 传 daemon 名大写 token（如 MATHS_D），以 ## 拼
 * SVC_<UPPER>_METHODS（C 预处理无法由小写 token 派生大写）；其余形参
 * 与 DAEMON_BOOT_FILL/DAEMON_BOOT_WIRE 同名透传。调用点行尾不加分号。
 */
#define DAEMON_MAIN(daemon_, upper_, cname_, env_debug_, sd_type_, tags_,      \
                    method_total_, pool_max_events_, pool_min_, pool_max_,     \
                    pool_queue_, concurrent_, activate_, attach_, teardown_,   \
                    sec_init_, sec_cleanup_)                                   \
    DAEMON_DECLARE_SHUTDOWN_METHOD(daemon_)                                    \
    static const daemon_method_entry_t SVC_METHODS[] = {                       \
        SVC_##upper_##_METHODS(DAEMON_METHOD_ENTRY)                            \
    };                                                                         \
                                                                               \
    int main(int argc, char **argv)                                            \
    {                                                                          \
        daemon_boot_t boot = {                                                 \
            DAEMON_BOOT_FILL(daemon_, cname_, env_debug_, sd_type_, tags_,     \
                             method_total_, pool_max_events_, pool_min_,       \
                             pool_max_, pool_queue_, concurrent_)              \
            DAEMON_BOOT_WIRE(SVC_OPS, SVC_METHODS, activate_, attach_,         \
                             teardown_, sec_init_, sec_cleanup_),              \
        };                                                                     \
        return daemon_boot(argc, argv, &boot);                                 \
    }

/**
 * @brief svc 钩子缺省策略（null object，0.1.19 §80）。
 *
 * 无对应策略的户经 DAEMON_BOOT_WIRE 引用本组符号，机制层单点提供
 * 空语义；签名逐一对齐 daemon_boot_t::svc_activate/svc_attach/
 * svc_teardown。实现: src/daemon/daemon_boot.c。
 */
int svc_activate_noop(daemon_event_driver_t *driver,
                      daemon_bootstrap_sd_t *bsd);
int svc_attach_noop(void *dispatcher);
void svc_teardown_noop(void);

/**
 * @brief Daemon 启动机制：parse -> init -> serve -> cleanup 全装配序。
 *
 * 实现（src/daemon/daemon_boot.c）逐行承载原生成 main() 装配骨架；
 * 返回值为进程退出码。错误路径 fail_driver/fail_svc 与原模板一致。
 */
int daemon_boot(int argc, char **argv, const daemon_boot_t *boot);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_MAIN_H */
