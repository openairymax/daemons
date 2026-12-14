/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_declare.h
 * @brief Daemon 符号声明宏与 RPC 薄壳宏（由 daemon_main.h 在公共头之后引入）。
 *
 * DAEMON_DECLARE_COMMON 生成 per-daemon 静态符号与信号/请求处理函数；
 * DAEMON_DECLARE_SHUTDOWN_METHOD 生成 L2 shutdown 方法；DAEMON_RPC_SHELL*
 * 与 DAEMON_M_DECL 为方法表薄壳 SSoT。本头不含 include，依赖 daemon_main.h
 * 已引入的公共头（无法脱离 daemon_main.h 单独包含）。
 */

#ifndef AIRY_RT_DAEMON_DECLARE_H
#define AIRY_RT_DAEMON_DECLARE_H

/**
 * @brief Generate the common global variables and signal-handler
 *        declarations for a daemon main.c.
 *
 * @param daemon_name  Daemon process name (e.g. "sched_d")
 * @param daemon_cname Daemon config and service name (e.g. "scheduler")
 * @param DEFAULT_TCP_PORT  TCP 端口符号（SSoT 引用，仅 --help 文案用）
 *
 * Generates variables:
 *   - static volatile sig_atomic_t g_running = 1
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
    static volatile sig_atomic_t g_running_##daemon_name = 1;                                                      \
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
        g_running_##daemon_name = 0;                                                                               \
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
        g_running_##daemon_name = 0;                                                     \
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

#endif /* AIRY_RT_DAEMON_DECLARE_H */
