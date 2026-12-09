/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_main.h
 * @brief Daemon 引导机制层：符号声明宏 + 启动策略包类型。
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
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if AIRY_PLATFORM_POSIX
#include <poll.h>
#include <unistd.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Generate the common global variables and signal-handler
 *        declarations for a daemon main.c.
 *
 * @param daemon_name  Daemon process name (e.g. "sched_d")
 * @param daemon_cname Daemon config and service name (e.g. "scheduler")
 * @param DEFAULT_TCP_PORT  TCP 端口符号（SSoT 引用，仅 --help 文案用）
 *
 * Generates variables:
 *   - static atomic_int g_running = 1
 *   - static airy_mtx_t g_running_lock
 *   - static method_dispatcher_t *g_dispatcher = NULL
 *   - static daemon_event_driver_t *g_event_driver = NULL
 *   - static daemon_bootstrap_sd_t *g_bsd = NULL
 *
 * Generates functions:
 *   - static void signal_handler(int sig)
 *   - static void svc_log_toggle_handler(int sig)
 *   - static void print_usage(const char *prog, const char *service_name)
 *   - static int daemon_handle_client(daemon_event_driver_t *driver,
 *         airy_sock_t client_fd, method_dispatcher_t *dispatcher)
 */
/* SIGTERM receipt trace: write directly to stderr (async-signal-safe,
 * bypasses the logging lock). The platform conditional must be outside
 * the macro - preprocessor directives (#if/#endif) cannot appear inside a
 * macro body, or '#' is taken as the stringize operator, causing "'#' is
 * not followed by a macro parameter". */
#if AIRY_PLATFORM_POSIX
#define DAEMON_SIG_RECEIVED_TRACE(daemon_name)                                                 \
    do {                                                                                       \
        static const char _sig_msg_##daemon_name[] =                                           \
            "[SIG] shutdown signal received, initiating graceful shutdown\n";                  \
        if (write(STDERR_FILENO, _sig_msg_##daemon_name, sizeof(_sig_msg_##daemon_name) - 1) < \
            0) {                                                                               \
            /* Ignored: signal trace dropped when stderr is unwritable    */                  \
        }                                                                                      \
    } while (0)
#else
#define DAEMON_SIG_RECEIVED_TRACE(daemon_name) ((void)0)
#endif

#define DAEMON_DECLARE_COMMON(daemon_name, daemon_cname, DEFAULT_TCP_PORT)                                         \
                                                                                                                   \
    static atomic_int g_running_##daemon_name = 1;                                                                 \
    static airy_mtx_t g_running_lock_##daemon_name;                                                                \
    static method_dispatcher_t *g_dispatcher_##daemon_name = NULL;                                                 \
    static daemon_event_driver_t *g_event_driver_##daemon_name = NULL;                                             \
    static daemon_bootstrap_sd_t *g_bsd_##daemon_name = NULL;                                                      \
                                                                                                                   \
    static inline void signal_handler_##daemon_name(int sig)                                                       \
    {                                                                                                              \
        (void)sig;                                                                                                 \
        /* Signal handlers must stay async-signal-safe: no mutex locks,     \
         * no logging calls - only an atomic flag set plus eventfd async-   \
         * safe wakeup, avoiding deadlock with the logging lock on exit.    \
         * daemon_event_driver_stop_async keeps the path purely async-safe.*/\
        atomic_store_explicit(&g_running_##daemon_name, 0, memory_order_seq_cst);                                  \
        if (g_event_driver_##daemon_name)                                                                          \
            daemon_event_driver_stop_async(g_event_driver_##daemon_name);                                          \
        /* Key-point trace: signal received (write is async-signal-safe,     \
         * bypasses the logging system to avoid deadlock; stderr for easy    \
         * diagnosis)                                                       */\
        DAEMON_SIG_RECEIVED_TRACE(daemon_name);                                                                    \
    }                                                                                                              \
                                                                                                                   \
    static inline void svc_log_toggle_handler_##daemon_name(int sig)                                               \
    {                                                                                                              \
        (void)sig;                                                                                                 \
        static int debug_mode = 0;                                                                                 \
        debug_mode = !debug_mode;                                                                                  \
        log_set_module_level("*", debug_mode ? LOG_LEVEL_DEBUG : LOG_LEVEL_INFO);                                  \
    }                                                                                                              \
                                                                                                                   \
    static inline void print_usage_##daemon_name(const char *prog)                                                 \
    {                                                                                                              \
        char buf[256];                                                                                             \
        fputs("AgentRT " #daemon_name " (" #daemon_cname ")\n", stdout);                                           \
        snprintf(buf, sizeof(buf), "Usage: %s [options]\n\n", prog);                                               \
        fputs(buf, stdout);                                                                                        \
        fputs("Options:\n", stdout);                                                                               \
        fputs("  --manager <path>   Configuration file path\n", stdout);                                           \
        fputs("  --tcp             Use TCP instead of Unix socket\n", stdout);                                     \
        fputs("  --help             Show this help\n", stdout);                                                    \
        fputs("\n", stdout);                                                                                       \
        fputs("Examples:\n", stdout);                                                                              \
        snprintf(buf, sizeof(buf), "  %s --manager " AIRY_CONFIG_DIR "/" #daemon_name ".yaml\n",                   \
                 prog);                                                                                            \
        fputs(buf, stdout);                                                                                        \
        snprintf(buf, sizeof(buf), "  %s --tcp  # TCP mode on port %d\n", prog, DEFAULT_TCP_PORT);                 \
        fputs(buf, stdout);                                                                                        \
    }                                                                                                              \
                                                                                                                   \
    static inline int daemon_handle_request_json_##daemon_name(                                   \
        const char *req_text, size_t req_len, method_dispatcher_t *dispatcher, airy_sock_t client_fd)              \
    {                                                                                                              \
        /* Parse + validate + dispatch, then emit the response through the  \
         * JSONRPC_SEND_* macros (routed to the thread's response sink when \
         * one is active, else written to client_fd). This function never   \
         * closes client_fd: the socket path closes it in                   \
         * daemon_handle_client_<daemon>, while the corekern path passes -1 \
         * and owns no fd at all (airy_sock_close(-1) is not called). */     \
        /* P0.18.2: mode A - CJSON_PARSE_GUARD auto-free + NULL check */                                              \
        CJSON_PARSE_GUARD(req, req_text, {                                                                           \
            AIRY_FREE(req_text);                                                                                     \
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_PARSE_ERROR, "Parse error: invalid JSON", -1);                     \
            return AIRY_ERR_GENERIC_FAIL;                                                                            \
        });                                                                                                          \
        if (getenv("AIRY_DAEMON_DUMP_REQ")) {                                                                        \
            __builtin_fprintf(stderr, "[AIRY-DUMP] %s req[%zu]=\"%.400s\"\n", #daemon_name, req_len,                 \
                              req_text);                                                                             \
        }                                                                                                            \
        AIRY_FREE(req_text);                                                                                        \
        cJSON *jsonrpc = cJSON_GetObjectItem(req, "jsonrpc");                                                       \
        cJSON *method = cJSON_GetObjectItem(req, "method");                                                         \
        cJSON *id = cJSON_GetObjectItem(req, "id");                                                                 \
        if (!cJSON_IsString(jsonrpc) || strcmp(jsonrpc->valuestring, "2.0") != 0 ||                                 \
            !cJSON_IsString(method) || !id) {                                                                       \
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_REQUEST, "Invalid Request", -1);                          \
            /* req is auto-freed by CJSON_AUTO_FREE */                                                              \
            return AIRY_ERR_GENERIC_FAIL;                                                                            \
        }                                                                                                           \
        int req_id = cJSON_IsNumber(id) ? id->valueint : 0;                                                         \
        SVC_LOG_DEBUG("Processing request: method=%s, id=%d", method->valuestring, req_id);                         \
        int dr = method_dispatcher_dispatch(dispatcher, req, jsonrpc_build_error, &client_fd);                      \
        if (dr != 0) {                                                                                              \
            /* dispatch's error path only builds the error string without  \
             * sending it (historical defect); resend here so the client   \
             * does not receive an empty response/EOF with no diagnosis. */\
            if (dr == AIRY_ERR_NOT_FOUND) {                                                                         \
                JSONRPC_SEND_ERROR(client_fd, JSONRPC_METHOD_NOT_FOUND, "Method not found",                        \
                                   req_id);                                                                        \
            } else if (dr == AIRY_ERR_PARSE_ERROR) {                                                                \
                JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_REQUEST, "Invalid request", req_id);                 \
            } else {                                                                                                \
                JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Internal error", req_id);                   \
            }                                                                                                       \
        }                                                                                                           \
        /* req is auto-freed by CJSON_AUTO_FREE */                                                                  \
        return 0;                                                                                                   \
    }                                                                                                              \
                                                                                                                   \
    static inline int daemon_handle_client_##daemon_name(                                         \
        airy_sock_t client_fd, method_dispatcher_t *dispatcher)                                                    \
    {                                                                                                              \
        /* Read the full JSON-RPC request frame. airy_daemon_read_request   \
         * loop-poll+recv's probing JSON completeness (mirroring the         \
         * client-side rpc_recv_response), so requests larger than the old  \
         * 64 KiB single-recv cap are no longer truncated and rejected.     \
         * This was a real failure path: llm.complete after a tool loop     \
         * feeds back large web_fetch results, grew past 64 KiB, got        \
         * truncated into a JSON parse error, and the final answer round    \
         * was silently killed (daily chat showed tool cards but never      \
         * streamed the final answer). */                                    \
        size_t req_len = 0;                                                                                         \
        const char *req_err = NULL;                                                                                 \
        char *req_text = airy_daemon_read_request(client_fd, &req_len, &req_err);                                    \
        if (!req_text) {                                                                                            \
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_REQUEST,                                                   \
                               req_err ? req_err : "Request read failed", -1);                                      \
            airy_sock_close(client_fd);                                                                            \
            return AIRY_ERR_GENERIC_FAIL;                                                                                  \
        }                                                                                                          \
        int rc = daemon_handle_request_json_##daemon_name(req_text, req_len, dispatcher, client_fd);                \
        /* req_text is owned and freed by handle_request_json (all paths); \
         * the fd stays ours: single-request-single-response-then-close. */ \
        airy_sock_close(client_fd);                                                                                \
        return rc;                                                                                                 \
    }                                                                                                              \
                                                                                                                   \
    static inline int daemon_on_client_##daemon_name(void *service_ctx,                    \
                                                                      airy_sock_t client_fd)                       \
    {                                                                                                              \
        (void)service_ctx;                                                                                         \
        return daemon_handle_client_##daemon_name(client_fd, g_dispatcher_##daemon_name);                          \
    }


/**
 * @brief Generate the standard L2 <ns>.shutdown method handler
 *        (02-l2-service-protocol.md §6.1).
 *
 * This method stays consistent with the signal-handling path: atomically
 * clears g_running_<daemon> + wakes the event driver
 * (daemon_event_driver_stop_async), so the main loop exits gracefully
 * (really effective, not a stub), then returns a success response to the
 * caller.
 *
 * Usage (main.c):
 *   1. Expand this macro after DAEMON_DECLARE_COMMON(...) (file top level)
 *      to generate the handler;
 *   2. Register it in register_rpc_methods():
 *        method_dispatcher_register(g_dispatcher_<daemon>, "shutdown",
 *                                   on_shutdown_method_<daemon>, NULL);
 *
 * @note user_data is passed &client_fd by daemon_handle_client_<daemon>,
 *       so *(airy_sock_t *)user_data is the client socket.
 */
#define DAEMON_DECLARE_SHUTDOWN_METHOD(daemon_name)                                      \
    static inline void on_shutdown_method_##daemon_name(cJSON *params, int id, void *user_data) \
    {                                                                                    \
        (void)params;                                                                    \
        /* Same as the signal handler: atomic flag + event-driver async-   \
         * wakeup (async-signal-safe path)                                  */          \
        atomic_store_explicit(&g_running_##daemon_name, 0, memory_order_seq_cst);        \
        if (g_event_driver_##daemon_name)                                                \
            daemon_event_driver_stop_async(g_event_driver_##daemon_name);                \
        cJSON *result = cJSON_CreateObject();                                            \
        cJSON_AddStringToObject(result, "status", "shutting_down");                      \
        JSONRPC_SEND_SUCCESS(*(airy_sock_t *)user_data, result, id);                     \
        SVC_LOG_INFO("RPC shutdown requested, initiating graceful shutdown");            \
    }

/**
 * @brief RPC 薄壳 SSoT 宏（0.1.19 L1 收敛）。
 *
 * method_dispatcher 以 method_fn 契约回调（user_data 实为 &client_fd），
 * 服务面 handle_* 只认 airy_sock_t。两个宏把该适配收敛到机制层唯一
 * 真值源：全树各 m_* 薄壳此前手写 4~5 行，109 处重复；收敛后调用点
 * 仅 1 行，壳体零漂移。
 *
 *   - DAEMON_RPC_SHELL(name, fn)  委托有 cJSON 参数的服务面
 *                                  fn(params, id, sock)
 *   - DAEMON_RPC_SHELL0(name, fn) 委托无参服务面 fn(id, sock)
 *
 * 调用点行尾不加分号（宏体自带 '}' 收尾），循 maths_d SVC_RPC_HANDLER
 * 先例；m_* 原型由生成头 svc_<d>.h 声明（manifest 唯一真值源）。
 */
#define DAEMON_RPC_SHELL(name, fn)                        \
    void m_##name(cJSON *params, int id, void *user_data) \
    {                                                     \
        fn(params, id, *(airy_sock_t *)user_data);        \
    }

#define DAEMON_RPC_SHELL0(name, fn)                       \
    void m_##name(cJSON *params, int id, void *user_data) \
    {                                                     \
        (void)params;                                     \
        fn(id, *(airy_sock_t *)user_data);                \
    }

/**
 * @brief 漏斗派发薄壳（0.1.19 §222 u78-1，循 maths_d 本地宏先例下沉）。
 *
 * 统一漏斗 fn(sock, method, params, id) 承载响应收敛策略（maths_d
 * svc_rpc_method 三路收敛），method 名以字符串形式传入；壳族只转参。
 * 调用点行尾不加分号，与 DAEMON_RPC_SHELL 同约定。
 */
#define DAEMON_RPC_SHELL_M(name, fn)                    \
    void m_##name(cJSON *params, int id, void *user_data) \
    {                                                     \
        fn(*(airy_sock_t *)user_data, #name, params, id); \
    }

/**
 * @brief 生成头 handler 原型展开器（SVC_<D>_RPC_METHODS X 宏单点展开）。
 *
 * m_<method> 原型与 .manifest rpc.methods 一一对应；生成头以本宏一次
 * 展开取代逐户手写声明块（0.1.19 §222 u78-1）。name 为清单中的方法名
 * 字符串，原型只用 fn，故不消费。
 */
#define DAEMON_M_DECL(name, fn) void fn(cJSON *params, int id, void *user_data);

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
    atomic_int *running;    /* 停止标志；信号可能在事件驱动就绪前到达 */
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
