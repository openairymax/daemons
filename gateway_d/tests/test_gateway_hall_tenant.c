// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_gateway_hall_tenant.c
 * @brief hall.* 租户隔离单测：同 task_id 跨租户不合并、指定 tenant_id 只返回该租户。
 */

#include "gateway_dispatch_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static char g_home[512];
static int g_run = 0;
static int g_pass = 0;

#define T_BEGIN(name) do { printf("  [TEST] %s ... ", name); g_run++; } while (0)
#define T_PASS() do { printf("PASS\n"); g_pass++; } while (0)
#define T_ASSERT(cond) do { \
    if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); return; } \
} while (0)

static void mkdir_p(const char *path)
{
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static void write_evt(const char *tenant, const char *state, const char *ts, const char *id)
{
    char dir[1024], path[1200], name[256];
    snprintf(dir, sizeof(dir), "%s/data/agentrt/hall/%s/taskX/result", g_home, tenant);
    mkdir_p(dir);
    snprintf(name, sizeof(name), "%s.taskX.result.%s.0001.json", tenant, ts);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *fp = fopen(path, "w");
    if (!fp)
        return;
    fprintf(fp,
            "{\"file\":{\"id\":\"%s\",\"category\":\"result\",\"schema\":\"task-file-v1\","
            "\"tenant_id\":\"%s\",\"task_id\":\"taskX\",\"node_id\":\"\","
            "\"ts_utc\":\"%s\",\"seq\":1,\"gseq\":1,\"prev_file\":\"\"},"
            "\"access\":{\"owner_role\":\"cognition\",\"write_roles\":[\"cognition\"],"
            "\"read_roles\":[\"cognition\"]},\"content\":{\"event\":\"task_state\","
            "\"state\":\"%s\",\"progress\":1,\"marker\":\"%s\"}}",
            name, tenant, ts, state, id);
    fclose(fp);
}

static char *rpc(const char *method, const char *params)
{
    char req[1024];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":%s}",
             method, params);
    cJSON *root = cJSON_Parse(req);
    if (!root)
        return NULL;
    char *resp = gateway_dispatch_hall_call(root, NULL);
    cJSON_Delete(root);
    return resp;
}

static void test_board(void)
{
    T_BEGIN("hall_board_tenant");
    char *resp = rpc("hall.board", "{}");
    T_ASSERT(resp != NULL);
    cJSON *r = cJSON_Parse(resp);
    free(resp);
    T_ASSERT(r != NULL);
    cJSON *entries = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "entries");
    T_ASSERT(cJSON_IsArray(entries) && cJSON_GetArraySize(entries) == 2);
    cJSON *e = cJSON_GetArrayItem(entries, 0);
    T_ASSERT(e != NULL && cJSON_IsString(cJSON_GetObjectItem(e, "tenant_id")));
    cJSON_Delete(r);

    resp = rpc("hall.board", "{\"tenant_id\":\"tA\"}");
    T_ASSERT(resp != NULL);
    r = cJSON_Parse(resp);
    free(resp);
    T_ASSERT(r != NULL);
    entries = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "entries");
    T_ASSERT(cJSON_IsArray(entries) && cJSON_GetArraySize(entries) == 1);
    e = cJSON_GetArrayItem(entries, 0);
    T_ASSERT(e != NULL &&
             strcmp(cJSON_GetObjectItem(e, "tenant_id")->valuestring, "tA") == 0);
    T_ASSERT(strcmp(cJSON_GetObjectItem(e, "state")->valuestring, "completed") == 0);
    cJSON_Delete(r);

    resp = rpc("hall.board", "{\"tenant_id\":\"tMissing\"}");
    T_ASSERT(resp != NULL);
    r = cJSON_Parse(resp);
    free(resp);
    T_ASSERT(r != NULL);
    entries = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "entries");
    T_ASSERT(cJSON_IsArray(entries) && cJSON_GetArraySize(entries) == 0);
    cJSON_Delete(r);
    T_PASS();
}

static void test_replay(void)
{
    T_BEGIN("hall_replay_tenant");
    char *resp = rpc("hall.replay", "{\"task_id\":\"taskX\",\"tenant_id\":\"tB\"}");
    T_ASSERT(resp != NULL);
    T_ASSERT(strstr(resp, "tA") == NULL);
    cJSON *r = cJSON_Parse(resp);
    free(resp);
    T_ASSERT(r != NULL);
    cJSON *evts = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "events");
    T_ASSERT(cJSON_IsArray(evts) && cJSON_GetArraySize(evts) == 1);
    cJSON *e = cJSON_GetArrayItem(evts, 0);
    T_ASSERT(strcmp(cJSON_GetObjectItem(e, "tenant_id")->valuestring, "tB") == 0);
    cJSON_Delete(r);
    T_PASS();
}

static void test_tasks(void)
{
    T_BEGIN("hall_tasks_tenant");
    char *resp = rpc("hall.tasks", "{}");
    T_ASSERT(resp != NULL);
    cJSON *r = cJSON_Parse(resp);
    free(resp);
    T_ASSERT(r != NULL);
    cJSON *res = cJSON_GetObjectItem(r, "result");
    T_ASSERT(cJSON_GetObjectItem(res, "total")->valuedouble == 2.0);
    cJSON_Delete(r);

    resp = rpc("hall.tasks", "{\"tenant_id\":\"tA\"}");
    T_ASSERT(resp != NULL);
    r = cJSON_Parse(resp);
    free(resp);
    T_ASSERT(r != NULL);
    res = cJSON_GetObjectItem(r, "result");
    T_ASSERT(cJSON_GetObjectItem(res, "total")->valuedouble == 1.0);
    cJSON_Delete(r);
    T_PASS();
}

int main(void)
{
    snprintf(g_home, sizeof(g_home), "/tmp/airymaxrt-gw-hall-tenant-%ld", (long)getpid());
    setenv("AIRY_HOME", g_home, 1);
    setenv("AIRY_DATA_DIR", "", 1);
    printf("test_gateway_hall_tenant: AIRY_HOME=%s\n", g_home);
    write_evt("tA", "completed", "20260101T000000100", "m-a");
    write_evt("tB", "failed", "20260101T000000200", "m-b");
    test_board();
    test_replay();
    test_tasks();
    printf("  %d/%d passed\n", g_pass, g_run);
    return g_pass == g_run ? 0 : 1;
}
