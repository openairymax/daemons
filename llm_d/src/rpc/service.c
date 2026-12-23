// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service.c
 * @brief LLM service 核心域：跨域桥、装配与生命周期。
 *
 * 2026-12-16 域拆分（962 行）：
 *   - service.c            跨域桥、装配与 create/destroy 生命周期（本文件）
 *   - service_endpoint.c   降级位阶快照与路由端点登记
 *   - service_stats.c      自托管观测面统计快照
 *   - service_slots.c      模型列表与角色槽位读写
 *   - service_int.h        四文件共享契约头
 *
 * Improvements:
 * 1. Fixed the non-portable stpcpy issue
 * 2. Unified error codes to AIRY_ERR_*
 * 3. Completed the YAML parsing logic
 * 4. Thread safety
 */

#include "service_int.h"

#include "daemon_defaults.h"
#include "daemon_platform_ext.h"

#include "rpc/prov_internal.h"
#include "rpc/service_boot.h"
#include "rpc/service_chain.h"

/* 装配头：仅用于可见 llm_svc_reg 原型（防签名漂移）。 */
#include "llm_d_internal.h"

/* 跨域桥（0.1.19 D5）：向装配域/RPC 方法域暴露 provider registry 句柄，
 * 使 struct llm_service 保持私有不被穿透。见 llm_d_internal.h 契约注释。 */
provider_registry_t *llm_svc_reg(const llm_service_t *svc)
{
    if (!svc)
        return NULL;
    const struct llm_service *s = (const struct llm_service *)svc;
    return s->registry;
}

/* 跨域桥（0.1.20 FanOut）：routing 配置按值出域，service_chain 由此不再
 * 解引用 struct llm_service，保持纯机制件身份。 */
void svc_chain_ctx(const llm_service_t *svc, llm_route_cfg_t *out)
{
    if (!out)
        return;
    if (!svc) {
        svc_chain_def(out);
        return;
    }
    *out = ((const struct llm_service *)svc)->route;
}

void svc_gen_ctx(const llm_service_t *svc, const char **model, int *max_out)
{
    if (model)
        *model = llm_service_default_model(svc);
    if (max_out)
        *max_out = svc ? ((const struct llm_service *)svc)->default_max_output_tokens : 0;
}

/* 跨域桥（0.1.20 FanOut）：注册表精确查找留在 rpc 域内，锁粒度与 0.1.19
 * 一致（持 svc->lock 查表，返回的 provider 由注册表世代保证存活）。 */
const provider_t *svc_find_prov(llm_service_t *svc, const char *model)
{
    if (!svc || !model)
        return NULL;
    struct llm_service *s = (struct llm_service *)svc;
    airy_mtx_lock(&s->lock);
    const provider_t *prov = provider_registry_find(s->registry, model);
    airy_mtx_unlock(&s->lock);
    return prov;
}

/* 跨域桥（0.1.21 B-1）：按能力位选路。只把「要不要流式」作为硬要求，
 * 加速器/显存等由 B-3 探测后经 provider_select_t 扩展；能力位未声明的
 * 候选仍可命中（保守可用），与旧「按名字取第一个」在缺省配置下等价。 */
const provider_t *svc_select_prov(llm_service_t *svc, const char *model, bool need_stream)
{
    if (!svc || !model)
        return NULL;
    struct llm_service *s = (struct llm_service *)svc;
    provider_select_t sel;

    __builtin_memset(&sel, 0, sizeof(sel));
    sel.model = model;
    sel.need_stream = need_stream ? 1 : 0;
    airy_mtx_lock(&s->lock);
    const provider_t *prov = provider_select(s->registry, &sel);
    airy_mtx_unlock(&s->lock);
    return prov;
}

/* 跨域桥（0.1.20 P-A）：请求层据此把「没有 provider」与「模型未配置」分开。 */
bool svc_reg_empty(llm_service_t *svc)
{
    if (!svc)
        return true;
    struct llm_service *s = (struct llm_service *)svc;
    airy_mtx_lock(&s->lock);
    size_t n = provider_reg_count(s->registry);
    airy_mtx_unlock(&s->lock);
    return n == 0;
}

/* 跨域桥（0.1.20 D2-7）：装配域按固定周期驱动检测、按信号触发应用，
 * struct llm_service 本身不出 rpc 域。 */
int llm_svc_cfg_tick(llm_service_t *svc, uint64_t now_ms)
{
    struct llm_service *s = (struct llm_service *)svc;
    if (!s)
        return -1;

    int hit = 0;
    if (svc_mw_tick(&s->mw, now_ms) > 0)
        hit = 1;
    if (svc_mw_tick(&s->mw_usr, now_ms) > 0)
        hit = 1;
    return hit;
}

int llm_svc_cfg_hup(llm_service_t *svc)
{
    struct llm_service *s = (struct llm_service *)svc;
    return s ? svc_mw_reload(&s->mw) : -1;
}

/* 计费/用量持久化路径 $AIRY_DATA_DIR/agentrt/llm_usage.json，重启不清零。 */
const char *llm_usage_state_path(void)
{
    static char path[1024];
    static int built;
    if (built)
        return path;
    const char *data_dir = airy_data_dir();
    char dir[1024];
    int dlen = data_dir ? snprintf(dir, sizeof(dir), "%s/agentrt", data_dir) : -1;
    if (dlen <= 0 || dlen >= (int)sizeof(dir) || airy_mkdir_p(dir) != 0)
        return NULL;
    int plen = snprintf(path, sizeof(path), "%s/llm_usage.json", dir);
    if (plen <= 0 || plen >= (int)sizeof(path))
        return NULL;
    built = 1;
    return path;
}

/* 组件装配：注册表 → 缓存 → 计费；任一失败由调用方统一回滚。 */
static int llm_parts_new(llm_service_t *svc, const service_config_t *base)
{
    svc->registry = provider_registry_create(base);
    if (!svc->registry) {
        SVC_LOG_ERROR("C-L02: SVC: CREATE-FAIL registry, STACK: llm_service_create");
        return -1;
    }
    svc->cache = cache_create_string_cache(base->llm_cache_capacity, base->llm_cache_ttl_sec);
    if (!svc->cache) {
        SVC_LOG_ERROR("C-L02: SVC: CREATE-FAIL cache, STACK: llm_service_create");
        return -1;
    }
    svc->cost = cost_tracker_create((const pricing_rule_t *)svc->rules, (int)svc->rule_count);
    if (!svc->cost) {
        SVC_LOG_ERROR("C-L02: SVC: CREATE-FAIL cost_tracker, STACK: llm_service_create");
        return -1;
    }
    return 0;
}

/* 创建失败回滚：各 destroy 对 NULL 安全，按装配反序释放。 */
static void llm_parts_drop(llm_service_t *svc)
{
    cost_tracker_destroy(svc->cost);
    cache_destroy(svc->cache);
    provider_registry_destroy(svc->registry);
    free_pricing_rules((pricing_rule_t *)svc->rules, (int)svc->rule_count);
    svc_swap_done(&svc->swap);
    airy_mtx_destroy(&svc->reload_lock);
    airy_mtx_destroy(&svc->lock);
    AIRY_FREE(svc);
}

/* 路由是进程级单例（llm_router.c）且 init 幂等；失败非致命，complete
 * 路径回退 find_provider。 */
static void llm_route_init(llm_service_t *svc)
{
    if (llm_router_init() != 0) {
        SVC_LOG_WARN(
            "C-L02: SVC: llm_router_init failed — routing disabled, falling back to find_provider");
        return;
    }
    register_router_endpoints(svc);
}

/* SIGHUP 应用回调（0.1.20 D2-7）：机制件只负责触发，切换语义全在本域。
 * 成功时副监视（用户覆盖）就地重照，新建的覆盖文件亦在此被纳入监视；
 * 主监视由 svc_mw_reload 自行 rebase，避免同一文件读两遍。 */
static int llm_cfg_apply(void *ud, char *why, size_t cap)
{
    llm_service_t *svc = (llm_service_t *)ud;
    if (!svc)
        return -1;

    int rc = llm_service_reload(svc);
    if (rc == AIRY_OK) {
        char up[1024];
        if (llm_boot_usr_path(up, sizeof(up)) &&
            strcmp(up, svc->cfg_path) != 0)
            (void)svc_mw_rebase(&svc->mw_usr, up);
        return 0;
    }
    if (rc == 1)
        return 1; /* 忙/退避：不产生失败事件，等下一次 SIGHUP */
    if (why && cap > 0)
        snprintf(why, cap, "reload rejected rc=%d", rc);
    return -1;
}

/* 0.1.19 §3.5 缺陷5 / 0.1.20 D2-7：对启动时真正消费的两份 model.yaml
 * 照快照并挂应用回调。manager 配置与用户覆盖 (A2-1) 只要路径不同即各
 * 照一份；缺席者 valid=0 静默停用，但 SIGHUP 仍可补救（回调已挂）。 */
static void llm_watch_cfg(llm_service_t *svc, const char *cfg)
{
    char up[1024];
    if (cfg) {
        (void)svc_mw_init(&svc->mw, cfg, "llm_d");
        /* 周期 0 = 机制件缺省（SVC_MW_INTERVAL_MS），与装配域的 tick 同源 */
        (void)svc_mw_hook(&svc->mw, llm_cfg_apply, svc, 0);
    }
    if (llm_boot_usr_path(up, sizeof(up)) && (!cfg || strcmp(cfg, up) != 0))
        (void)svc_mw_init(&svc->mw_usr, up, "llm_d");
}

llm_service_t *llm_service_create(const char *config_path)
{
    llm_service_t *svc = (llm_service_t *)AIRY_CALLOC(1, sizeof(llm_service_t));
    if (!svc) {
        SVC_LOG_ERROR(
            "C-L02: SVC: CREATE-FAIL allocate service context, STACK: llm_service_create");
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    /* CALLOC 全零会让 depth=0，必须显式落缺省（0.1.19 §3.8.4 A3）。 */
    svc_chain_def(&svc->route);

    if (airy_mtx_init(&svc->lock) != 0) {
        SVC_LOG_ERROR("C-L02: SVC: CREATE-FAIL init lock, STACK: llm_service_create");
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }
    if (airy_mtx_init(&svc->reload_lock) != 0) {
        SVC_LOG_ERROR("C-L02: SVC: CREATE-FAIL init reload_lock, STACK: llm_service_create");
        airy_mtx_destroy(&svc->lock);
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }
    if (svc_swap_init(&svc->swap, SVC_SWAP_DRAIN_MS) != 0) {
        SVC_LOG_ERROR("C-L02: SVC: CREATE-FAIL init swap, STACK: llm_service_create");
        airy_mtx_destroy(&svc->reload_lock);
        airy_mtx_destroy(&svc->lock);
        AIRY_FREE(svc);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }
    if (config_path)
        AIRY_STRNCPY_TERM(svc->cfg_path, config_path, sizeof(svc->cfg_path));

    /* 0.1.19 §3.8.4 A4：routing 段随 boot 一次读入；缺失即保持 off。 */
    llm_boot_t b;
    llm_boot_fill(&b, config_path);
    llm_boot_apply(svc, &b);

    if (svc->route.mode == SVC_CHAIN_AUTO)
        SVC_LOG_INFO("C-L02: SVC: routing=auto depth=%d on=0x%x budget_ms=%d", svc->route.depth,
                     svc->route.on_mask, svc->route.budget_ms);

    if (llm_parts_new(svc, &b.base) != 0) {
        llm_boot_drop(&b);
        llm_parts_drop(svc);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }
    /* 注册表已深拷贝 provider 配置，暂存态（含用户覆盖合并结果）释放；
     * 空注册表的 ERROR 证据由 boot_prov_load 在根因处一次性留证。 */
    llm_boot_drop(&b);

    /* 加载历史计费/用量累计（幂等，无文件则跳过）。 */
    const char *usage_path = llm_usage_state_path();
    if (usage_path) {
        if (cost_tracker_load(svc->cost, usage_path) == 0)
            SVC_LOG_INFO("C-L02: SVC: cost state loaded from %s", usage_path);
        else
            SVC_LOG_WARN("C-L02: SVC: cost state load failed (ignored) path=%s", usage_path);
    }

    llm_route_init(svc);
    llm_watch_cfg(svc, config_path);

    /* 0.1.21 A-8：声明 = 注册 = 生效。未闭合即拒绝启动，不以默认值兜底；
     * 逃生开关只降级为 ESCAPED 告警，不放宽对账本身。 */
    if (llm_boot_attest(svc) != 0) {
        llm_service_destroy(svc);
        AIRY_ERROR_NULL(AIRY_ERR_SVC_CONFIG, "config attestation rejected");
    }

    SVC_LOG_INFO("C-L02: SVC: CREATE-OK pricing_rules=%d llm_cache_capacity=%zu cache_ttl=%u",
                 (int)svc->rule_count, b.base.llm_cache_capacity, b.base.llm_cache_ttl_sec);
    return svc;
}

void llm_service_destroy(llm_service_t *svc)
{
    if (!svc)
        return;

    SVC_LOG_INFO("C-L02: SVC: DESTROY");

    /* 退休表：热重载排空超时后旧装载仍未归零，只能留到这里统一释放。 */
    for (int i = 0; i < svc->retired_n; i++) {
        if (svc->retired[i].registry)
            provider_registry_destroy(svc->retired[i].registry);
        if (svc->retired[i].rules)
            free_pricing_rules(svc->retired[i].rules, svc->retired[i].rule_count);
    }
    svc->retired_n = 0;

    if (svc->registry) {
        provider_registry_destroy(svc->registry);
        svc->registry = NULL;
    }

    if (svc->cache) {
        cache_destroy(svc->cache);
        svc->cache = NULL;
    }

    if (svc->cost) {
        /* 退出前保存计费/用量累计，重启后不清零。 */
        const char *usage_path = llm_usage_state_path();
        if (usage_path && cost_tracker_save(svc->cost, usage_path) == 0)
            SVC_LOG_INFO("C-L02: SVC: cost state saved to %s", usage_path);
        cost_tracker_destroy(svc->cost);
        svc->cost = NULL;
    }

    if (svc->rules) {
        free_pricing_rules((pricing_rule_t *)svc->rules, (int)svc->rule_count);
        svc->rules = NULL;
        svc->rule_count = 0;
    }

    /* Destroy the global router singleton.
     * Note: the router is a process-level global singleton; this assumes
     * llm_service is a single instance in the daemon (paired with
     * llm_router_init on the create path). llm_router_init is idempotent, so
     * it can be re-initialized when the service is recreated. Each test is a
     * separate executable process, so there is no cross-instance global-state
     * pollution. */
    llm_router_destroy();

    svc_swap_done(&svc->swap);
    airy_mtx_destroy(&svc->reload_lock);
    airy_mtx_destroy(&svc->lock);
    AIRY_FREE(svc);
}

const char *llm_service_default_model(const llm_service_t *svc)
{
    if (!svc)
        return NULL;
    return svc->default_model[0] ? svc->default_model : NULL;
}

provider_registry_t *svc_registry(const llm_service_t *svc)
{
    return svc ? svc->registry : NULL;
}
