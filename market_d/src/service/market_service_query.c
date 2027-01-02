// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file market_service_query.c
 * @brief Market 只读查询域：关键字检索 + 已安装清单 + 更新检查。
 *
 * 检索与清单两族函数共享同一套「判定 -> 倍增收集」骨架，本文件以
 * scan() 单点承载该骨架，四族入口只提供判定谓词与文案；全部函数仅持
 * service->lock 读快照，不改变服务状态。
 */

#include "airy_memory.h"
#include "error.h"
#include "platform.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "market_service_internal.h"

typedef bool (*mk_pick_t)(const void *item, const char *q);

enum { MK_INIT_CAP = 16 };

/* 关键字命中：空查询放行，否则在 id / name / description 任一命中。 */
static bool pick_text(const char *id, const char *name, const char *desc, const char *q)
{
    if (!q || !q[0])
        return true;
    return strstr(id, q) || strstr(name, q) || (desc && strstr(desc, q));
}

static bool pick_agent(const void *item, const char *q)
{
    const agent_info_t *a = (const agent_info_t *)item;

    return pick_text(a->agent_id, a->name, a->description, q);
}

static bool pick_skill(const void *item, const char *q)
{
    const skill_info_t *s = (const skill_info_t *)item;

    return pick_text(s->skill_id, s->name, s->description, q);
}

/* 已安装：可用或错误态的都仍需向调用方暴露，便于上层展示与重试。 */
static bool pick_live(const void *item, const char *q)
{
    const agent_info_t *a = (const agent_info_t *)item;

    (void)q;
    return a->status == AGENT_STATUS_AVAILABLE || a->status == AGENT_STATUS_ERROR;
}

static bool pick_all(const void *item, const char *q)
{
    (void)item;
    (void)q;
    return true;
}

/**
 * @brief 按谓词收集快照，结果数组倍增扩容。
 *
 * 倍增溢出视为容量上限，返回已收集部分；分配失败则释放、解锁并上报，
 * 由本函数直接返回负错误码。
 */
static int scan(market_service_t *svc, bool skills, mk_pick_t pick,
                const search_params_t *params, const char *fn, const char *alloc_msg,
                const char *resize_msg, void ***out, size_t *n)
{
    const void *const *items;
    size_t total, cap = MK_INIT_CAP, found = 0, skipped = 0;
    void **res = (void **)AIRY_MALLOC(sizeof(*res) * cap);

    if (!res) {
        SVC_LOG_ERROR("%s: allocation failed (%s)", fn, alloc_msg);
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, alloc_msg);
    }

    airy_mtx_lock(&svc->lock);
    items = skills ? (const void *const *)svc->skills : (const void *const *)svc->agents;
    total = skills ? svc->skill_count : svc->agent_count;

    for (size_t i = 0; i < total; i++) {
        void **tmp;

        if (!pick(items[i], params ? params->query : NULL))
            continue;
        if (params && skipped < params->offset) {
            skipped++;
            continue;
        }
        if (found >= cap) {
            if (cap > SIZE_MAX / (2 * sizeof(*res)))
                break;
            tmp = (void **)AIRY_REALLOC(res, 2 * cap * sizeof(*res));
            if (!tmp) {
                SVC_LOG_ERROR("%s: resize failed at %zu slots (%s)", fn, cap, resize_msg);
                AIRY_FREE(res);
                airy_mtx_unlock(&svc->lock);
                AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, resize_msg);
            }
            res = tmp;
            cap *= 2;
        }
        res[found++] = (void *)items[i];
        if (params && params->limit > 0 && found >= params->limit)
            break;
    }
    airy_mtx_unlock(&svc->lock);

    *out = res;
    *n = found;
    return 0;
}

int market_service_search_agents(market_service_t *service, const search_params_t *params,
                                 agent_info_t ***agents, size_t *count)
{
    void **arr = NULL;
    int rc;

    if (!service || !params || !agents || !count || !service->initialized) {
        SVC_LOG_ERROR("market_service_search_agents: NULL parameter or not initialized "
                      "(service=%p, params=%p, agents=%p, count=%p, initialized=%d)",
                      (const void *)service, (const void *)params, (const void *)agents,
                      (const void *)count, service ? service->initialized : -1);
        return AIRY_ERR_INVALID_PARAM;
    }

    rc = scan(service, false, pick_agent, params, "market_service_search_agents",
              "failed to allocate search results", "failed to resize search results", &arr,
              count);
    if (rc < 0)
        return rc;
    *agents = (agent_info_t **)arr;
    return 0;
}

int market_service_search_skills(market_service_t *service, const search_params_t *params,
                                 skill_info_t ***skills, size_t *count)
{
    void **arr = NULL;
    int rc;

    if (!service || !params || !skills || !count || !service->initialized)
        return AIRY_ERR_INVALID_PARAM;

    rc = scan(service, true, pick_skill, params, "market_service_search_skills",
              "failed to allocate skill search results", "failed to resize skill search results",
              &arr, count);
    if (rc < 0)
        return rc;
    *skills = (skill_info_t **)arr;
    return 0;
}

int market_service_get_installed_agents(market_service_t *service, agent_info_t ***agents,
                                        size_t *count)
{
    void **arr = NULL;
    int rc;

    if (!service || !agents || !count || !service->initialized)
        return AIRY_ERR_INVALID_PARAM;

    rc = scan(service, false, pick_live, NULL, "market_service_get_installed_agents",
              "failed to allocate installed agents list", "failed to resize installed agents list",
              &arr, count);
    if (rc < 0)
        return rc;
    *agents = (agent_info_t **)arr;
    return 0;
}

int market_service_get_installed_skills(market_service_t *service, skill_info_t ***skills,
                                        size_t *count)
{
    void **arr = NULL;
    int rc;

    if (!service || !skills || !count || !service->initialized)
        return AIRY_ERR_INVALID_PARAM;

    rc = scan(service, true, pick_all, NULL, "market_service_get_installed_skills",
              "failed to allocate installed skills list", "failed to resize installed skills list",
              &arr, count);
    if (rc < 0)
        return rc;
    *skills = (skill_info_t **)arr;
    return 0;
}

/* 解析 x.y.z 版本号；允许缺省尾段（如 1.2），缺失段按 0 处理。
 * strict 合规禁 sscanf（banned_functions.h 毒化），按 %lu.%lu.%lu
 * 语义手写点分解析：段首非数字即停（seg==0 判失败），段间遇
 * 非点亦停，多余段忽略。 */
static int mk_ver_parse(const char *s, unsigned long v[3])
{
    v[0] = v[1] = v[2] = 0;
    if (!s || !s[0])
        return -1;
    int seg = 0;
    const char *p = s;
    while (seg < 3) {
        if (*p < '0' || *p > '9')
            break;
        unsigned long cur = 0;
        while (*p >= '0' && *p <= '9') {
            cur = cur * 10UL + (unsigned long)(*p - '0');
            p++;
        }
        v[seg++] = cur;
        if (*p == '.')
            p++;
        else
            break;
    }
    return seg >= 1 ? 0 : -1;
}

/* 版本比较：a>b 返回 1，相等 0，a<b 返回 -1。 */
static int mk_ver_cmp(const unsigned long a[3], const unsigned long b[3])
{
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i])
            return a[i] > b[i] ? 1 : -1;
    }
    return 0;
}

/* 读取已安装清单里的 version：present=false 表示尚未落盘安装；
 * 清单存在但 version 缺失/为空时返回明确错误，绝不回退到占位版本。 */
static int mk_read_installed_version(const char *base, const char *id, const char *file,
                                     char **version, bool *present)
{
    char path[1200];
    int n = snprintf(path, sizeof(path), "%s/%s/%s", base, id, file);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        SVC_LOG_ERROR("market_service_check_update: install path too long (id=%s)", id);
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "update check: install path too long");
    }

    FILE *fp = fopen(path, "r");
    if (!fp) {
        if (errno == ENOENT) {
            *present = false;
            return 0;
        }
        SVC_LOG_WARN("market_service_check_update: cannot open %s (errno=%d)", path, errno);
        AIRY_ERROR(AIRY_ERR_IO, "update check: cannot read installed metadata");
    }

    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0 || fsize > 1024 * 1024) {
        fclose(fp);
        SVC_LOG_WARN("market_service_check_update: invalid metadata size %ld (%s)", fsize, path);
        AIRY_ERROR(AIRY_ERR_IO, "update check: invalid installed metadata");
    }

    char *data = (char *)AIRY_MALLOC((size_t)fsize + 1);
    if (!data) {
        fclose(fp);
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to allocate metadata buffer");
    }
    size_t nread = fread(data, 1, (size_t)fsize, fp);
    fclose(fp);
    if (nread != (size_t)fsize) {
        AIRY_FREE(data);
        AIRY_ERROR(AIRY_ERR_IO, "update check: read installed metadata failed");
    }
    data[nread] = '\0';

    cJSON *root = cJSON_Parse(data);
    AIRY_FREE(data);
    if (!root) {
        SVC_LOG_WARN("market_service_check_update: invalid metadata JSON (%s)", path);
        AIRY_ERROR(AIRY_ERR_IO, "update check: invalid installed metadata");
    }

    const cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (!cJSON_IsString(ver) || !ver->valuestring || !ver->valuestring[0]) {
        cJSON_Delete(root);
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "update check: installed version missing");
    }
    *version = AIRY_STRDUP(ver->valuestring);
    cJSON_Delete(root);
    if (!*version)
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to duplicate installed version");
    *present = true;
    return 0;
}

int market_service_check_update(market_service_t *service, const char *id, bool *has_update,
                                char **latest_version)
{
    if (!service || !id || !has_update || !latest_version || !service->initialized)
        return AIRY_ERR_INVALID_PARAM;

    *has_update = false;
    *latest_version = NULL;

    char *latest = NULL;
    char *storage = NULL;
    const char *file = "agent.json";
    bool found = false;

    airy_mtx_lock(&service->lock);
    for (size_t i = 0; i < service->agent_count; i++) {
        if (strcmp(service->agents[i]->agent_id, id) == 0) {
            latest = service->agents[i]->version ? AIRY_STRDUP(service->agents[i]->version) : NULL;
            storage = service->config.storage_path ? AIRY_STRDUP(service->config.storage_path) :
                                                     AIRY_STRDUP(market_default_storage("agents"));
            found = true;
            break;
        }
    }
    if (!found) {
        for (size_t i = 0; i < service->skill_count; i++) {
            if (strcmp(service->skills[i]->skill_id, id) == 0) {
                latest = service->skills[i]->version ? AIRY_STRDUP(service->skills[i]->version) :
                                                       NULL;
                storage = service->config.storage_path ? AIRY_STRDUP(service->config.storage_path) :
                                                         AIRY_STRDUP(
                                                             market_default_storage("skills"));
                file = "skill.json";
                found = true;
                break;
            }
        }
    }
    airy_mtx_unlock(&service->lock);

    if (!found) {
        AIRY_FREE(latest);
        AIRY_FREE(storage);
        AIRY_ERROR(AIRY_ERR_NOT_FOUND, "update check: id not found");
    }
    if (!latest || !latest[0]) {
        AIRY_FREE(latest);
        AIRY_FREE(storage);
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "update check: latest version missing");
    }
    if (!storage) {
        AIRY_FREE(latest);
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to snapshot storage path");
    }

    char *installed = NULL;
    bool present = false;
    int rc = mk_read_installed_version(storage, id, file, &installed, &present);
    if (rc != 0) {
        AIRY_FREE(latest);
        AIRY_FREE(storage);
        return rc;
    }
    /* 尚无安装清单：以市场登记版本作为当前版本，避免把“未安装”误报为有更新。 */
    if (!present)
        installed = AIRY_STRDUP(latest);
    if (!installed) {
        AIRY_FREE(latest);
        AIRY_FREE(storage);
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "failed to duplicate installed version");
    }

    unsigned long lv[3], iv[3];
    if (mk_ver_parse(latest, lv) != 0 || mk_ver_parse(installed, iv) != 0) {
        SVC_LOG_WARN("market_service_check_update: unparsable version (latest=%s, installed=%s)",
                     latest, installed);
        AIRY_FREE(latest);
        AIRY_FREE(installed);
        AIRY_FREE(storage);
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "update check: invalid version format");
    }

    *has_update = mk_ver_cmp(lv, iv) > 0;
    *latest_version = latest;

    AIRY_FREE(installed);
    AIRY_FREE(storage);
    return 0;
}
