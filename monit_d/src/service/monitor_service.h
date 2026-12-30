/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file monitor_service.h
 * @brief Monitoring-service interface definitions.
 * @details Handles system monitoring, metrics collection, alert management
 *          and log recording.
 */

#ifndef AIRY_RT_MONITOR_SERVICE_H
#define AIRY_RT_MONITOR_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** @brief Monitoring-service config. */
typedef struct {
    uint32_t metrics_collection_interval_ms;
    uint32_t health_check_interval_ms;
    uint32_t log_flush_interval_ms;
    uint32_t alert_check_interval_ms;
    char *log_file_path;
    char *metrics_storage_path;
    bool enable_tracing;
    bool enable_alerting;
    double loop_threshold;
} monitor_config_t;

/** @brief Metric type. */
typedef enum {
    METRIC_TYPE_COUNTER,
    METRIC_TYPE_GAUGE, /**<  gauge */
    METRIC_TYPE_HISTOGRAM,
    METRIC_TYPE_SUMMARY,
    METRIC_TYPE_COUNT
} metric_type_t;

/** @brief Alert level. */
typedef enum {
    ALERT_LEVEL_INFO,
    ALERT_LEVEL_WARNING,
    ALERT_LEVEL_ERROR,
    ALERT_LEVEL_CRITICAL,
    ALERT_LEVEL_COUNT
} alert_level_t;

/** @brief Metric info. */
typedef struct {
    char *name;
    char *description;
    metric_type_t type;
    char **labels;
    size_t label_count;
    double value;
    uint64_t timestamp;
} metric_info_t;

/** @brief Alert info. */
typedef struct {
    char *alert_id;
    char *message;
    alert_level_t level;
    char *service_name;
    char *resource_id;
    char **labels;
    size_t label_count;
    uint64_t timestamp;
    bool is_resolved;
} alert_info_t;

/** @brief Log level. */
#include <logging.h>
#ifndef LOG_LEVEL_WARNING
#define LOG_LEVEL_WARNING LOG_LEVEL_WARN
#endif

/** @brief Log info. */
typedef struct {
    log_level_t level;
    char *message;
    char *service_name;
    char *file;
    int line;
    char *function;
    uint64_t timestamp;
    char **context;
    size_t context_count;
} log_info_t;

/** @brief Health-check result. */
typedef struct {
    char *service_name;
    bool is_healthy;
    char *status_message;
    uint64_t timestamp;
    int error_code;
} health_check_result_t;

/** @brief Monitoring-service handle. */
typedef struct monitor_service monitor_service_t;

/**
 * @brief Create a monitoring service.
 * @param manager Config info
 * @param service Output parameter, returns the created service handle
 * @return 0 on success, non-zero error code
 */
int monitor_service_create(const monitor_config_t *manager, monitor_service_t **service);

/**
 * @brief Destroy a monitoring service.
 * @param service Service handle
 * @return 0 on success, non-zero error code
 */
int monitor_service_destroy(monitor_service_t *service);

/**
 * @brief Record a metric.
 * @param service Service handle
 * @param metric Metric info
 * @return 0 on success, non-zero error code
 */
int monitor_service_record_metric(monitor_service_t *service, const metric_info_t *metric);

/**
 * @brief Record a log entry (ring buffer, capped at MAX_LOG_ENTRIES).
 * @param service Service handle
 * @param log Log info (strings are copied)
 * @return 0 on success, non-zero error code
 */
int monit_svc_record_log(monitor_service_t *service, const log_info_t *log);

/**
 * @brief Run configured periodic work (health/log/alert) when due.
 * @param service Service handle
 */
void monit_svc_tick(monitor_service_t *service);

/**
 * @brief Get the immutable runtime config (intervals, paths, toggles).
 * @param service Service handle
 * @return Read-only config pointer, or NULL when @p service is NULL
 */
const monitor_config_t *monit_svc_config(const monitor_service_t *service);

/**
 * @brief Trigger an alert.
 * @param service Service handle
 * @param alert Alert info
 * @return 0 on success, non-zero error code
 */
int monitor_service_trigger_alert(monitor_service_t *service, const alert_info_t *alert);

/**
 * @brief Resolve an alert.
 * @param service Service handle
 * @param alert_id Alert ID
 * @return 0 on success, non-zero error code
 */
int monitor_service_resolve_alert(monitor_service_t *service, const char *alert_id);

/**
 * @brief Run a health check.
 * @param service Service handle
 * @param service_name Service name
 * @param result Output parameter, returns the health-check result
 * @return 0 on success, non-zero error code
 */
int monitor_service_health_check(monitor_service_t *service, const char *service_name,
                                 health_check_result_t **result);

/**
 * @brief Get metric data.
 * @param service Service handle
 * @param metric_name Metric name
 * @param metrics Output parameter, returns the metric-data array
 * @param count Output parameter, returns the metric count
 * @return 0 on success, non-zero error code
 */
int monitor_service_get_metrics(monitor_service_t *service, const char *metric_name,
                                metric_info_t ***metrics, size_t *count);

/**
 * @brief Get the alert list.
 * @param service Service handle
 * @param alerts Output parameter, returns the alert array
 * @param count Output parameter, returns the alert count
 * @return 0 on success, non-zero error code
 */
int monitor_service_get_alerts(monitor_service_t *service, alert_info_t ***alerts, size_t *count);

/**
 * @brief Generate a monitoring report.
 * @param service Service handle
 * @param report Output parameter, returns the report content
 * @return 0 on success, non-zero error code
 */
int monitor_service_generate_report(monitor_service_t *service, char **report);


/** @brief Agent execution state. */
typedef enum {
    AGENT_STATE_CREATED = 0,
    AGENT_STATE_INITIALIZING,
    AGENT_STATE_READY,
    AGENT_STATE_RUNNING,
    AGENT_STATE_WAITING,
    AGENT_STATE_THINKING,
    AGENT_STATE_EXECUTING,
    AGENT_STATE_EXECUTING_TOOL,
    AGENT_STATE_PAUSED,
    AGENT_STATE_COMPLETED,
    AGENT_STATE_FAILED,
    AGENT_STATE_CANCELLED,
    AGENT_STATE_STUCK,
    AGENT_STATE_COUNT
} agent_execution_state_t;

/** @brief Loop-detection mode. */
typedef enum {
    LOOP_DETECTION_TIME_BASED = 0,
    LOOP_DETECTION_PATTERN_BASED,
    LOOP_DETECTION_RESOURCE_BASED,
    LOOP_DETECTION_HYBRID
} loop_detection_mode_t;

/** @brief Agent execution trace point. */
typedef struct {
    uint64_t timestamp;
    agent_execution_state_t state;
    char *location;
    size_t loop_count;
    size_t memory_usage;
    double cpu_usage;
} agent_trace_point_t;

/** @brief Loop-detection config.
 *
 *  采样点已记录真实内存/CPU 用量（agent_trace_point_t.memory_usage/cpu_usage），
 *  但 resource_threshold 尚无绝对阈值语义可判定，RESOURCE_BASED 模式在启动
 *  轨迹时显式告警并退化为不检测，不做伪判定。
 *  原 enable_auto_recovery 无任何恢复实现可挂接，已删除避免“配了不生效”。
 */
typedef struct {
    loop_detection_mode_t mode;
    uint64_t max_execution_time_ms; /**< 0 = 不启用时间判据 */
    size_t max_loop_iterations;
    size_t pattern_window_size;
    double resource_threshold;
    bool enable_alerting;
} loop_detection_config_t;

/** @brief 模式重复率判定阈值默认值：窗口内重复点对占比超过它即判为循环。 */
#define MONITOR_DEFAULT_LOOP_THRESHOLD 0.5

/** @brief Default loop-detection config.
 *
 *  时间判据默认关闭（0）：30s 级别的时间阈值会把正常长任务误判为循环，
 *  需要时间判据的调用方须显式设置 max_execution_time_ms。
 */
#define LOOP_DETECTION_CONFIG_DEFAULT \
    {.mode = LOOP_DETECTION_HYBRID,   \
     .max_execution_time_ms = 0,      \
     .max_loop_iterations = 1000,     \
     .pattern_window_size = 10,       \
     .resource_threshold = 0.9,       \
     .enable_alerting = true}

/** @brief Agent execution trace. */
typedef struct {
    char *agent_id; /**< Agent ID */
    char *task_id;
    char *trace_id; /**< Trace ID */
    agent_execution_state_t current_state;
    uint64_t start_time;
    uint64_t end_time;
    uint64_t last_update_time;
    int status;
    char *service_name;
    agent_trace_point_t *trace_points;
    size_t trace_point_count;
    size_t trace_point_capacity;
    /** update 路径累计的状态推进次数。迭代上限判据必须用它而不是
     *  trace_point_count：后者在容量（MONITOR_TRACE_POINT_CAPACITY）处
     *  封顶，默认 max_loop_iterations=1000 永远达不到。 */
    uint64_t iteration_count;
    size_t loop_detection_count;
    bool is_suspected_loop;
    bool loop_detected;
    double loop_confidence;
    char **locations;
    uint64_t *location_times;
    size_t location_count;
    /** 该轨迹生效的循环检测配置（start 时从入参复制或填默认，见
     *  service_agent_trace.c）；update 路径据此逐点检测。 */
    loop_detection_config_t loop_config;
    /** 上次资源采样基线：用于计算增量 CPU 占用率。 */
    double last_cpu_s;
    uint64_t last_cpu_wall_ms;
} agent_execution_trace_t;

/**
 * @brief Start monitoring an agent execution.
 *
 * @param service Monitoring-service handle
 * @param agent_id Agent ID
 * @param task_id Task ID
 * @param loop_config Loop-detection config (NULL = default config)
 * @param trace Output parameter, returns the execution-trace handle
 * @return 0 on success, non-zero error code
 */
int monitor_service_start_agent_trace(monitor_service_t *service, const char *agent_id,
                                      const char *task_id,
                                      const loop_detection_config_t *loop_config,
                                      agent_execution_trace_t **trace);

/**
 * @brief Update the agent execution state.
 *
 * @param service Monitoring-service handle
 * @param trace Execution-trace handle
 * @param new_state New state
 * @param location Location info
 * @return 0 on success, non-zero error code
 */
int monitor_service_update_agent_state(monitor_service_t *service, agent_execution_trace_t *trace,
                                       agent_execution_state_t new_state, const char *location);

/**
 * @brief Check for a loop.
 *
 * @param service Monitoring-service handle
 * @param trace Execution-trace handle
 * @param is_loop Output parameter, whether it is a loop
 * @param confidence Output parameter, detection confidence (0.0-1.0)
 * @return 0 on success, non-zero error code
 */
int monitor_service_check_loop(monitor_service_t *service, agent_execution_trace_t *trace,
                               bool *is_loop, double *confidence);

/**
 * @brief End agent-execution monitoring.
 *
 * @param service Monitoring-service handle
 * @param trace Execution-trace handle
 * @param final_state Final state
 * @return 0 on success, non-zero error code
 */
int monitor_service_end_agent_trace(monitor_service_t *service, agent_execution_trace_t *trace,
                                    agent_execution_state_t final_state);

/**
 * @brief Export an agent-execution trace.
 *
 * @param service Monitoring-service handle
 * @param trace Execution-trace handle
 * @param format Export format ("json", "csv", "text")
 * @param data Output parameter, returns the exported data
 * @param size Output parameter, returns the data size
 * @return 0 on success, non-zero error code
 */
int monitor_service_export_agent_trace(monitor_service_t *service, agent_execution_trace_t *trace,
                                       const char *format, char **data, size_t *size);

/**
 * @brief Get the active-agent list.
 *
 * @param service Monitoring-service handle
 * @param agent_ids Output parameter, returns the Agent-ID array
 * @param count Output parameter, returns the agent count
 * @return 0 on success, non-zero error code
 */
int monitor_service_get_active_agents(monitor_service_t *service, char ***agent_ids, size_t *count);

/** @brief 一条轨迹的只读快照（定点数组，脱离服务锁后仍有效）。 */
typedef struct {
    char trace_id[64];
    char operation_name[128];
    char service_name[64];
    uint64_t start_time;
    uint64_t end_time;
    int status;
    int state;
    size_t span_count;
} monitor_trace_info_t;

/**
 * @brief 列出已记录的全部轨迹（含已结束），供观测面导出。
 *
 * @param service Monitoring-service handle
 * @param out Output parameter, returns the snapshot array (OWNER, AIRY_FREE)
 * @param count Output parameter, returns the entry count
 * @return 0 on success, non-zero error code
 */
int monitor_traces(monitor_service_t *service, monitor_trace_info_t **out,
                                size_t *count);

/** @brief 活跃轨迹表的查表操作类别（monit_trace_apply）。 */
typedef enum {
    MONIT_TRACE_OP_UPDATE = 0, /**< 推进状态 */
    MONIT_TRACE_OP_END,        /**< 结束并释放句柄 */
    MONIT_TRACE_OP_EXPORT      /**< 导出轨迹数据 */
} monit_trace_op_t;

/**
 * @brief 登记一个刚 start 的轨迹句柄（RPC 用薄封装）。
 *
 * @param service Monitoring-service handle
 * @param trace start 返回的轨迹句柄
 * @return AIRY_SUCCESS；AIRY_ERR_INVALID_PARAM 参数非法；AIRY_ENOMEM 活跃表满
 */
int monit_trace_add(monitor_service_t *service, agent_execution_trace_t *trace);

/**
 * @brief 按 trace_id 查表并原子化执行操作（查找与调用同一临界区，无 TOCTOU）。
 *
 * UPDATE/EXPORT 在 trace_lock 内直接调用（被调方不再取该锁）；END 先在锁内
 * 摘除槽位再解锁调用（end 自身取 trace_lock，且在锁外调用避免死锁）。
 *
 * @param service Monitoring-service handle
 * @param trace_id 轨迹 ID
 * @param op 操作类别
 * @param state 目标状态（UPDATE/END 使用）
 * @param arg UPDATE 的 location / EXPORT 的 format / END 忽略
 * @param data EXPORT 输出参数，导出数据（调用方 AIRY_FREE）
 * @param size EXPORT 输出参数，数据长度
 * @return AIRY_SUCCESS；AIRY_ERR_NOT_FOUND 无匹配活跃轨迹；
 *         AIRY_ERR_INVALID_PARAM 参数非法
 */
int monit_trace_apply(monitor_service_t *service, const char *trace_id, monit_trace_op_t op,
                      int state, const char *arg, char **data, size_t *size);

#endif /* AIRY_RT_MONITOR_SERVICE_H */
