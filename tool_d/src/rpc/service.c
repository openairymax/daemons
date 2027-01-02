// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

#include "airy_memory.h"
/**
 * @file service.c
 * @brief Tool service 生命周期/注册表/统计/资源释放/交互审批域。
 */

#include "daemon_defaults.h"
#include "daemon_security.h"
#include "error.h"
#include "core/executor.h"
#include "core/executor_gate.h"
#include "core/approval_gate.h"
#include "daemon_platform_ext.h"
#include "rpc/service.h"
#include "svc_logger.h"
#include "rpc/tool_service_internal.h"
#include "tool_d_internal.h"

#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>

/* 执行面 worker 数由策略侧 svc.c 配置；定义于此使服务可独立链接测试。 */
int g_tool_max_workers = 0;

static int svc_cache_ttl(void)
{
    const char *v = getenv("AIRY_TOOL_CACHE_TTL_SEC");
    return v && atoi(v) > 0 ? atoi(v) : 30;
}

/* D8：注册表可见性谓词适配器——把工具可用性视图接到 registry 过滤点。 */
static int svc_tool_up(const char *tool_id, void *ud)
{
    return tool_avail_ok((tool_avail_t *)ud, tool_id);
}

tool_service_t *tool_service_create(const char *config_path)
{

    tool_service_t *svc = (tool_service_t *)AIRY_CALLOC(1, sizeof(tool_service_t));
    if (!svc) {
        SVC_LOG_ERROR("Failed to allocate tool service");
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    if (airy_mtx_init(&svc->lock) != 0) {
        SVC_LOG_ERROR("Failed to initialize service lock");
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }

    svc->registry = tool_registry_create(NULL);
    if (!svc->registry) {
        SVC_LOG_ERROR("Failed to create registry");
        airy_mtx_destroy(&svc->lock);
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    /* D8：可用性视图 + 可见性谓词。视图建立失败降级为不过滤（WARN），
     * 不阻断服务主面。谓词与 builtin 依赖声明（service_builtin.c）合流，
     * 使"能力存在"与"依赖可用"绑定。 */
    svc->avail = tool_avail_new();
    if (svc->avail)
        tool_registry_filter(svc->registry, svc_tool_up, svc->avail);
    else
        SVC_LOG_ERROR("C-L06: TOOL-AVAIL: view unavailable, exposure filtering disabled");

    tool_executor_config_t exec_config;
    __builtin_memset(&exec_config, 0, sizeof(exec_config));
    exec_config.timeout_sec = AIRY_DEFAULT_TIMEOUT_SEC;
    /* 社区反馈③ config 旋钮：svc.c 自 config daemon.max_workers 提取的
     * worker 数落进 executor 配置面（executor_pool 起池时消费；env
     * AIRY_TOOL_EXEC_WORKERS 在池侧仍具更高优先级）。 */
    exec_config.max_workers = g_tool_max_workers;

    svc->executor = tool_executor_create_ex(&exec_config);
    if (!svc->executor) {
        SVC_LOG_ERROR("Failed to create executor");
        tool_avail_free(svc->avail);
        tool_registry_destroy(svc->registry);
        airy_mtx_destroy(&svc->lock);
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    /* R1-a: 执行面隔离池——tool.execute 不再阻塞 RPC 共享处理池线程
     * （慢工具挤占 approve/list/health_check、并发审批等待占满池导致
     * 批准死锁的根因修复）。池创建失败视同服务创建失败。 */
    svc->exec_pool = executor_pool_new(svc->executor);
    if (!svc->exec_pool) {
        SVC_LOG_ERROR("Failed to create executor pool");
        tool_executor_destroy(svc->executor);
        tool_avail_free(svc->avail);
        tool_registry_destroy(svc->registry);
        airy_mtx_destroy(&svc->lock);
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    /* P3.17 (ACC-DT18): enable tool approval by default
     * (enable_approval=true). Create approval_ctx and inject it into the
     * executor so every tool execution must pass Cupolas safety-dome
     * approval. executor.c is fail-closed: without an injected approval_ctx
     * it refuses execution. daemon_security uses a fail-closed ACL: no ACL
     * entry = denied. Deployment must register authorized tools via
     * daemon_security_add_acl_rule(). */
    {
        /* 工具授权 ACL 的权威源：$AIRY_CONFIG_DIR/cupolas/permission_rules.yaml
         * （安装器随 AIRY_HOME/config/cupolas 落地，公共头
         * daemon_security.h 亦以此路径为 SSoT）。此前仅依赖 AIRY_AGENT_ACL
         * 环境变量，daemon 由 /daemon start 拉起时环境变量易丢失，导致 ACL 空、
         * 所有 agent 工具调用被 fail-closed 拒绝（agent 任务无法执行）。
         * 文件不存在时仅告警（保持 fail-closed 语义），不阻断启动。 */
        static daemon_security_config_t sec_cfg;
        __builtin_memset(&sec_cfg, 0, sizeof(sec_cfg));
        /* 生产默认面必须显式给出：daemon_security_init 以 config 非空为
         * 权威，零值结构体会把权限/审计全部关闭，而权限检查是 fail-closed
         * 的——子系统关闭等价于拒绝一切工具调用（register_builtin_tools
         * 逐条写入的 ACL 也将永不生效）。vault 无凭据后端，保持关闭。 */
        sec_cfg.sanitize_level = SANITIZE_LEVEL_HIGH;
        sec_cfg.enable_permission_cache = true;
        sec_cfg.enable_audit_logging = true;
        sec_cfg.enable_vault = false;
        static char rules_path[1024];
        const char *cfg_dir = airy_config_dir();
        if (cfg_dir && cfg_dir[0]) {
            int plen = snprintf(rules_path, sizeof(rules_path), "%s/cupolas/permission_rules.yaml",
                                cfg_dir);
            if (plen > 0 && plen < (int)sizeof(rules_path))
                sec_cfg.permission_rules_path = rules_path;
        }
        daemon_security_init(&sec_cfg, NULL);
    }

    /* P1-7：内置工具注册失败一律 fail-closed。此前只 LOG 后继续，结果
     * 是工具从 catalog 里静默消失、而 ACL 仍按 id 放行，模型调用得到
     * 「工具不存在/未执行」。注册失败意味着契约表损坏或注册表容量错配，
     * 必须让服务起不来，交给 supervisor 暴露故障。 */
    if (register_builtin_tools(svc) != 0) {
        SVC_LOG_ERROR("P1-7: builtin tool registration failed — refuse to serve (fail-closed)");
        tool_service_destroy(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "builtin tool registration failed");
    }

    /* Static ACL pre-authorization from AIRY_AGENT_ACL (server deployments
     * without an interactive approver). Must run after daemon_security_init
     * AND after the builtin registry is complete——ACL 不得先于目录生效。 */
    tool_service_register_acl_from_env();

    /* P3.17 (ACC-DT18): enable tool approval by default
     * (enable_approval=true). Create the default approval gate and inject it
     * into the executor so every tool execution must pass Cupolas
     * safety-dome approval. executor.c is fail-closed: without an injected
     * gate it refuses execution. daemon_security uses a fail-closed ACL: no
     * ACL entry = denied. Deployment must register authorized tools via
     * daemon_security_add_acl_rule(). */
    approval_gate_t *gate = gate_create_default();
    exec_set_gate(svc->executor, gate);
    if (gate) {
        SVC_LOG_INFO("C-L05: Default tool approval gate attached (enable_approval=true)");
    } else {
        SVC_LOG_ERROR("C-L05: Failed to create default approval gate — "
                      "executor will fail-closed on all tool executions");
    }

    svc->validator = tool_validator_create();
    if (!svc->validator) {
        SVC_LOG_ERROR("Failed to create validator");
        tool_executor_destroy(svc->executor);
        tool_avail_free(svc->avail);
        tool_registry_destroy(svc->registry);
        daemon_security_shutdown();
        airy_mtx_destroy(&svc->lock);
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    svc->cache = cache_create_string_cache(1024, svc_cache_ttl());
    if (!svc->cache) {
        SVC_LOG_WARN("Cache creation failed, continuing without cache");
    }

    SVC_LOG_INFO("Tool service initialized successfully");
    return svc;
}

int tool_service_shutdown(tool_service_t *svc, int grace_ms)
{
    if (!svc || !svc->exec_pool)
        return AIRY_OK;
    return executor_pool_shutdown(svc->exec_pool, grace_ms);
}

void tool_service_destroy(tool_service_t *svc)
{
    if (!svc)
        return;

    /* 先收口执行面（drain 在途 job），再释放其依赖的 executor */
    if (svc->exec_pool) {
        executor_pool_free(svc->exec_pool);
        svc->exec_pool = NULL;
    }

    if (svc->registry) {
        tool_registry_destroy(svc->registry);
        svc->registry = NULL;
    }

    if (svc->avail) {
        tool_avail_free(svc->avail);
        svc->avail = NULL;
    }

    if (svc->executor) {
        tool_executor_destroy(svc->executor);
        svc->executor = NULL;
    }

    if (svc->validator) {
        tool_validator_destroy(svc->validator);
        svc->validator = NULL;
    }

    if (svc->cache) {
        cache_destroy(svc->cache);
        svc->cache = NULL;
    }

    airy_mtx_destroy(&svc->lock);
    AIRY_FREE(svc);

    /* 安全域随服务对称收口（audit 句柄关闭、vault provider 释放）；
     * shutdown 幂等，未初始化时为 no-op。 */
    daemon_security_shutdown();
}

int tool_service_register(tool_service_t *svc, const tool_metadata_t *meta)
{
    if (!svc || !meta || !meta->id) {
        SVC_LOG_ERROR("Invalid parameters to tool_service_register");
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&svc->lock);
    int ret = tool_registry_add(svc->registry, meta);
    airy_mtx_unlock(&svc->lock);

    if (ret == 0) {
        SVC_LOG_INFO("Registered tool: %s", meta->id);
    } else {
        SVC_LOG_ERROR("Failed to register tool: %s", meta->id);
    }

    return ret;
}

int tool_service_replace(tool_service_t *svc, const tool_metadata_t *meta)
{
    if (!svc || !meta || !meta->id) {
        SVC_LOG_ERROR("Invalid parameters to tool_service_replace");
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&svc->lock);
    int ret = reg_replace(svc->registry, meta);
    airy_mtx_unlock(&svc->lock);

    if (ret == 0)
        SVC_LOG_INFO("Replaced tool: %s", meta->id);
    else
        SVC_LOG_WARN("Failed to replace tool: %s rc=%d", meta->id, ret);

    return ret;
}

tool_metadata_t *tool_service_get(tool_service_t *svc, const char *tool_id)
{
    if (!svc || !tool_id) {
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    airy_mtx_lock(&svc->lock);
    tool_metadata_t *meta = tool_registry_get(svc->registry, tool_id);
    airy_mtx_unlock(&svc->lock);

    return meta;
}

char *tool_service_list(tool_service_t *svc)
{
    return tool_service_list_ex(svc, 0);
}

char *tool_service_list_ex(tool_service_t *svc, int include_denied)
{
    if (!svc) {
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    airy_mtx_lock(&svc->lock);
    char *json = tool_catalog_json(svc->registry, include_denied);
    airy_mtx_unlock(&svc->lock);

    return json;
}

tool_avail_t *tool_service_avail(tool_service_t *svc)
{
    return svc ? svc->avail : NULL;
}

char *tool_service_get_stats(tool_service_t *svc)
{
    if (!svc)
        return NULL;

    char *list = tool_service_list(svc);
    cJSON *arr = list ? cJSON_Parse(list) : NULL;
    int tool_count = arr ? cJSON_GetArraySize(arr) : 0;
    if (arr)
        cJSON_Delete(arr);
    AIRY_FREE(list);

    cJSON *root = cJSON_CreateObject();
    if (!root)
        return NULL;
    cJSON_AddStringToObject(root, "daemon", "tool_d");
    cJSON_AddNumberToObject(root, "tools", tool_count);
    uint64_t exec_total = atomic_load_explicit(&svc->exec_total, memory_order_relaxed);
    uint64_t exec_fail = atomic_load_explicit(&svc->exec_fail, memory_order_relaxed);
    uint64_t exec_ms_total = atomic_load_explicit(&svc->exec_ms_total, memory_order_relaxed);
    cJSON_AddNumberToObject(root, "exec_total", (double)exec_total);
    cJSON_AddNumberToObject(root, "exec_fail", (double)exec_fail);
    cJSON_AddNumberToObject(root, "exec_ms_total", (double)exec_ms_total);
    cJSON_AddNumberToObject(root, "avg_exec_ms",
                            exec_total ? (double)exec_ms_total / (double)exec_total : 0.0);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

void tool_result_free(tool_result_t *res)
{
    if (!res)
        return;
    AIRY_FREE(res->output);
    AIRY_FREE(res->error);
    AIRY_FREE(res);
}

void tool_metadata_clear(tool_metadata_t *meta)
{
    if (!meta)
        return;
    AIRY_FREE(meta->id);
    AIRY_FREE(meta->name);
    AIRY_FREE(meta->description);
    AIRY_FREE(meta->executable);
    AIRY_FREE(meta->permission_rule);
    for (size_t i = 0; i < meta->param_count; ++i) {
        AIRY_FREE((void *)meta->params[i].name);
        AIRY_FREE((void *)meta->params[i].schema);
    }
    AIRY_FREE(meta->params);
    AIRY_MEMSET(meta, 0, sizeof(*meta));
}

void tool_metadata_free(tool_metadata_t *meta)
{
    if (!meta)
        return;
    tool_metadata_clear(meta);
    AIRY_FREE(meta);
}

static char *meta_dup(const char *s)
{
    return s ? AIRY_STRDUP(s) : NULL;
}

/* Byte-copy src into dst, then re-own every string/array so the copy can be
 * released independently. A partial failure leaves dst clearable. */
int tool_metadata_copy(tool_metadata_t *dst, const tool_metadata_t *src)
{
    if (!dst || !src)
        return -1;
    *dst = *src;
    dst->id = meta_dup(src->id);
    dst->name = meta_dup(src->name);
    dst->description = meta_dup(src->description);
    dst->executable = meta_dup(src->executable);
    dst->permission_rule = meta_dup(src->permission_rule);
    dst->params = NULL;
    dst->param_count = 0;
    if (!src->param_count || !src->params)
        return 0;
    dst->params = (tool_param_t *)AIRY_CALLOC(src->param_count, sizeof(*dst->params));
    if (!dst->params)
        goto fail;
    for (size_t i = 0; i < src->param_count; ++i) {
        dst->param_count = i + 1;
        dst->params[i] = src->params[i];
        dst->params[i].name = meta_dup(src->params[i].name);
        dst->params[i].schema = meta_dup(src->params[i].schema);
        if ((src->params[i].name && !dst->params[i].name) ||
            (src->params[i].schema && !dst->params[i].schema))
            goto fail;
    }
    return 0;
fail:
    tool_metadata_clear(dst);
    return -1;
}

tool_metadata_t *tool_metadata_clone(const tool_metadata_t *src)
{
    if (!src)
        return NULL;
    tool_metadata_t *dst = (tool_metadata_t *)AIRY_MALLOC(sizeof(*dst));
    if (dst && tool_metadata_copy(dst, src) != 0) {
        AIRY_FREE(dst);
        dst = NULL;
    }
    return dst;
}

char *svc_int_pending(tool_service_t *svc)
{
    if (!svc || !svc->executor) {
        return NULL;
    }
    return exec_int_pending(svc->executor);
}

int svc_int_resolve(tool_service_t *svc, const char *request_id,
                    const char *decision)
{
    if (!svc || !request_id || !decision) {
        return AIRY_ERR_INVALID_PARAM;
    }
    if (!svc->executor) {
        return AIRY_ERR_NOT_FOUND;
    }
    return exec_int_resolve(svc->executor, request_id, decision);
}
