/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file tool_job_store.c
 * @brief C-11 作业句柄落盘域：槽位、历史记录读写、淘汰与 wire JSON。
 */

#include "tool_job_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "airy_memory.h"
#include "atomic_compat.h"
#include "error.h"
#include "io.h"
#include "platform_paths.h"
#include "platform_time.h"
#include "svc_logger.h"

char *job_dup(const char *s)
{
    return s ? AIRY_STRDUP(s) : NULL;
}

void job_release(struct job_entry *e)
{
    if (!e || atomic_fetch_sub(&e->refs, 1) != 1)
        return;
    AIRY_FREE(e->info.output);
    AIRY_FREE(e->info.error);
    AIRY_FREE(e->params);
    AIRY_FREE(e->principal);
    airy_cancel_token_destroy(&e->cancel_token);
    AIRY_FREE(e);
}

struct job_entry *job_slot(tooljob_t *j)
{
    for (int i = 0; i < TOOL_JOB_SLOTS; i++) {
        if (!j->slots[i]) {
            struct job_entry *e = AIRY_CALLOC(1, sizeof(struct job_entry));
            if (!e)
                return NULL;
            if (airy_cancel_token_init(&e->cancel_token) != 0) {
                AIRY_FREE(e);
                return NULL;
            }
            atomic_init(&e->refs, 1);
            return j->slots[i] = e;
        }
    }
    return NULL;
}

void job_path(tooljob_t *j, const char *id, char *buf, size_t cap)
{
    snprintf(buf, cap, "%s/%s.json", j->root, id);
}

/* 终态记录落盘：单文件覆盖写，读回失败按无记录处理。 */
void job_save(tooljob_t *j, const tool_job_info_t *info)
{
    char path[TOOL_JOB_ROOT_MAX + TOOL_JOB_ID_MAX + 16];
    cJSON *obj = tooljob_json(info);
    char *text;

    if (!obj)
        return;
    text = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!text)
        return;
    job_path(j, info->id, path, sizeof(path));
    if (airy_io_write_file(path, text, (size_t)-1) != 0)
        SVC_LOG_WARN("tool job %s persist failed: %s", info->id, path);
    cJSON_free(text);
}

static void job_field(cJSON *obj, const char *key, char *buf, size_t cap)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);

    if (cJSON_IsString(it) && it->valuestring)
        snprintf(buf, cap, "%s", it->valuestring);
}

static int job_state_parse(const char *name, tool_job_state_t *out)
{
    if (!name)
        return AIRY_ERR_INVALID_PARAM;
    for (int s = TOOL_JOB_RUNNING; s <= TOOL_JOB_CANCELLING; s++) {
        if (strcmp(tooljob_state((tool_job_state_t)s), name) == 0) {
            *out = (tool_job_state_t)s;
            return 0;
        }
    }
    return AIRY_ERR_INVALID_PARAM;
}

/* 解析落盘记录；失败时不占用 out 的 output/error（调用方可直接丢弃）。 */
static int job_parse(const char *text, tool_job_info_t *out)
{
    cJSON *obj = cJSON_Parse(text);
    cJSON *it;
    int rc = AIRY_ERR_INVALID_PARAM;

    if (!obj)
        return rc;
    AIRY_MEMSET(out, 0, sizeof(*out));
    job_field(obj, "job_id", out->id, sizeof(out->id));
    job_field(obj, "tool_id", out->tool_id, sizeof(out->tool_id));
    job_field(obj, "agent_id", out->agent_id, sizeof(out->agent_id));
    it = cJSON_GetObjectItemCaseSensitive(obj, "state");
    if (!out->id[0] || !cJSON_IsString(it) ||
        job_state_parse(it->valuestring, &out->state) != 0)
        goto done;
    it = cJSON_GetObjectItemCaseSensitive(obj, "created_ms");
    out->created_ms = cJSON_IsNumber(it) ? (uint64_t)it->valuedouble : 0;
    it = cJSON_GetObjectItemCaseSensitive(obj, "finished_ms");
    out->finished_ms = cJSON_IsNumber(it) ? (uint64_t)it->valuedouble : 0;
    it = cJSON_GetObjectItemCaseSensitive(obj, "exit_code");
    out->exit_code = cJSON_IsNumber(it) ? it->valueint : 0;
    it = cJSON_GetObjectItemCaseSensitive(obj, "err_code");
    out->err_code = cJSON_IsNumber(it) ? it->valueint : 0;
    it = cJSON_GetObjectItemCaseSensitive(obj, "timeout_sec");
    out->timeout_sec = cJSON_IsNumber(it) ? it->valueint : 0;
    it = cJSON_GetObjectItemCaseSensitive(obj, "output");
    if (cJSON_IsString(it) && it->valuestring)
        out->output = job_dup(it->valuestring);
    it = cJSON_GetObjectItemCaseSensitive(obj, "error");
    if (cJSON_IsString(it) && it->valuestring)
        out->error = job_dup(it->valuestring);
    it = cJSON_GetObjectItemCaseSensitive(obj, "risk");
    out->risk = cJSON_IsNumber(it) ? it->valueint : 0;
    job_field(obj, "risk_reason", out->risk_reason, sizeof(out->risk_reason));
    job_field(obj, "params_sum", out->params_sum, sizeof(out->params_sum));
    job_field(obj, "output_sum", out->output_sum, sizeof(out->output_sum));
    job_field(obj, "approval", out->approval, sizeof(out->approval));
    job_field(obj, "sandbox", out->sandbox, sizeof(out->sandbox));
    rc = 0;
done:
    cJSON_Delete(obj);
    return rc;
}

/* 容量满时淘汰最早结束的作业；全在运行中则不腾位。 */
int job_evict(tooljob_t *j)
{
    char path[TOOL_JOB_ROOT_MAX + TOOL_JOB_ID_MAX + 16];
    struct job_entry *old = NULL;

    for (int i = 0; i < TOOL_JOB_SLOTS; i++) {
        struct job_entry *e = j->slots[i];
        if (!e || e->info.state == TOOL_JOB_RUNNING ||
            e->info.state == TOOL_JOB_CANCELLING || atomic_load(&e->refs) > 1)
            continue;
        if (!old || e->info.finished_ms < old->info.finished_ms)
            old = e;
    }
    if (!old)
        return AIRY_ERR_BUSY;
    for (int i = 0; i < TOOL_JOB_SLOTS; i++) {
        if (j->slots[i] == old) {
            j->slots[i] = NULL;
            break;
        }
    }
    j->count--;
    job_path(j, old->info.id, path, sizeof(path));
    job_release(old);
    airy_io_remove_file(path);
    return 0;
}

/* 启动时读回历史记录；上次运行中的作业视为守护重启中断，改为失败。 */
void job_load(tooljob_t *j)
{
    char path[TOOL_JOB_ROOT_MAX + TOOL_JOB_ID_MAX + 16];
    char **files = NULL;
    size_t n = 0;

    if (airy_io_mkdir_p(j->root, 0755) != 0) {
        SVC_LOG_WARN("tool job root unavailable: %s", j->root);
        return;
    }
    if (airy_io_list_files(j->root, &files, &n) != 0)
        return;
    for (size_t i = 0; i < n; i++) {
        tool_job_info_t info;
        struct job_entry *e;
        char *text = NULL;

        if (!strstr(files[i], ".json"))
            continue;
        snprintf(path, sizeof(path), "%s/%s", j->root, files[i]);
        if (airy_io_read_file(path, &text, NULL) != 0)
            continue;
        if (job_parse(text, &info) != 0) {
            AIRY_FREE(text);
            continue;
        }
        AIRY_FREE(text);
        if (info.state == TOOL_JOB_RUNNING || info.state == TOOL_JOB_CANCELLING) {
            info.state = TOOL_JOB_FAILED;
            info.err_code = AIRY_ERR_STATE_ERROR;
            info.finished_ms = airy_time_wall_ms();
            info.error = job_dup("daemon restarted during job");
            job_save(j, &info);
        }
        e = job_slot(j);
        if (!e && job_evict(j) == 0)
            e = job_slot(j);
        if (!e) {
            tooljob_rel(&info);
            break;
        }
        e->jobs = j;
        e->info = info;
        e->principal = job_dup(info.agent_id);
        j->count++;
    }
    airy_io_free_list(files, n);
    if (j->count)
        SVC_LOG_INFO("tool job store loaded %d record(s) from %s", j->count, j->root);
}

void job_id_make(tooljob_t *j, char *buf, size_t cap)
{
    j->seq++;
    snprintf(buf, cap, "job-%llu-%04u", (unsigned long long)airy_time_wall_ms(),
             j->seq % 10000u);
}

const char *tooljob_state(tool_job_state_t state)
{
    switch (state) {
    case TOOL_JOB_RUNNING:
        return "running";
    case TOOL_JOB_DONE:
        return "done";
    case TOOL_JOB_FAILED:
        return "failed";
    case TOOL_JOB_CANCELLED:
        return "cancelled";
    case TOOL_JOB_TIMED_OUT:
        return "timed_out";
    case TOOL_JOB_CANCELLING:
        return "cancelling";
    default:
        return "unknown";
    }
}

cJSON *tooljob_json(const tool_job_info_t *info)
{
    cJSON *obj;

    if (!info)
        return NULL;
    obj = cJSON_CreateObject();
    if (!obj)
        return NULL;
    cJSON_AddStringToObject(obj, "job_id", info->id);
    cJSON_AddStringToObject(obj, "tool_id", info->tool_id);
    cJSON_AddStringToObject(obj, "agent_id", info->agent_id);
    cJSON_AddStringToObject(obj, "state", tooljob_state(info->state));
    cJSON_AddNumberToObject(obj, "created_ms", (double)info->created_ms);
    cJSON_AddNumberToObject(obj, "finished_ms", (double)info->finished_ms);
    cJSON_AddNumberToObject(obj, "exit_code", info->exit_code);
    cJSON_AddNumberToObject(obj, "err_code", info->err_code);
    cJSON_AddNumberToObject(obj, "timeout_sec", info->timeout_sec);
    if (info->output)
        cJSON_AddStringToObject(obj, "output", info->output);
    if (info->error)
        cJSON_AddStringToObject(obj, "error", info->error);
    cJSON_AddNumberToObject(obj, "risk", info->risk);
    cJSON_AddStringToObject(obj, "risk_reason", info->risk_reason);
    cJSON_AddStringToObject(obj, "params_sum", info->params_sum);
    cJSON_AddStringToObject(obj, "output_sum", info->output_sum);
    cJSON_AddStringToObject(obj, "approval", info->approval);
    cJSON_AddStringToObject(obj, "sandbox", info->sandbox);
    return obj;
}

void tooljob_rel(tool_job_info_t *info)
{
    if (!info)
        return;
    AIRY_FREE(info->output);
    AIRY_FREE(info->error);
    info->output = NULL;
    info->error = NULL;
}

int tooljob_clamp(int timeout_sec)
{
    const char *env = getenv("AIRY_TOOL_TIMEOUT_MAX_SEC");
    int max = env ? atoi(env) : TOOL_JOB_MAX_TIMEOUT;

    if (timeout_sec <= 0)
        return 0;
    if (max < 1)
        max = TOOL_JOB_MAX_TIMEOUT;
    return timeout_sec > max ? max : timeout_sec;
}

const char *tooljob_root(void)
{
    static AIRY_THREAD_LOCAL char buf[TOOL_JOB_ROOT_MAX];
    const char *data = airy_data_dir();

    snprintf(buf, sizeof(buf), "%s/agentrt/jobs", data ? data : ".");
    return buf;
}
