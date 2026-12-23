// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_prov_store.c
 * @brief 0.1.21 g7：桌面 provider 保存/删除 RPC 后端回归
 *
 * 验收口径：
 *   1. save_provider 持久化托管 JSON + secrets.env(0600)，热重载后模型可路由，
 *      重复保存不丢密钥（沿用 api_key_env）
 *   2. delete_provider 校验默认模型/槽位引用，拒绝被占用；解除后删除并写
 *      tombstone，重启服务仍抑制主配置 provider
 *   3. 校验非法的 id/model/baseUrl/apiKey/重复模型
 *   4. 删除支持桌面列表 id（model-<model>）映射到属主 provider
 */

#include "llm_service.h"
#include "rpc/prov_store.h"
#include "rpc/service.h"

#include "airy_prov/registry.h"
#include "error.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int test_count;
static int fail_count;

static void check_int(const char *name, int got, int want)
{
    test_count++;
    if (got != want) {
        printf("    FAIL: %s: got %d, want %d\n", name, got, want);
        fail_count++;
    }
}

static void check_str(const char *name, const char *got, const char *want)
{
    test_count++;
    if (!got || strcmp(got, want) != 0) {
        printf("    FAIL: %s: got \"%s\", want \"%s\"\n", name, got ? got : "(null)", want);
        fail_count++;
    }
}

static void check_has(const char *name, const char *hay, const char *needle)
{
    test_count++;
    if (!hay || !strstr(hay, needle)) {
        printf("    FAIL: %s: \"%s\" not found in %s\n", name, needle, hay ? hay : "(null)");
        fail_count++;
    }
}

static char g_root[256];
static char g_cfg[256];
static char g_store[512];
static char g_secrets[512];

static int put_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    fputs(text, f);
    fclose(f);
    return 0;
}

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    static char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static cJSON *provider_req(const char *id, const char *type, const char *base_url,
                           const char *model, const char *api_key)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "id", id);
    cJSON_AddStringToObject(c, "name", id);
    cJSON_AddStringToObject(c, "type", type);
    cJSON_AddStringToObject(c, "baseUrl", base_url);
    cJSON_AddStringToObject(c, "model", model);
    if (api_key)
        cJSON_AddStringToObject(c, "apiKey", api_key);
    return c;
}

static const char kCfg[] = "global:\n"
                           "  default_model: alpha\n"
                           "  default_provider: pa\n"
                           "models:\n"
                           "  - name: alpha\n"
                           "    model_id: alpha\n"
                           "    provider: pa\n"
                           "    base_url: http://127.0.0.1:9/v1\n"
                           "  - name: solo\n"
                           "    model_id: solo\n"
                           "    provider: psolo\n"
                           "    base_url: http://127.0.0.1:9/v1\n";

static int setup_env(char *cfg_dir, size_t cfg_cap)
{
    snprintf(g_root, sizeof(g_root), "/tmp/airy_llm_provstore_%ld", (long)getpid());
    if (mkdir(g_root, 0700) != 0)
        return 1;
    snprintf(cfg_dir, cfg_cap, "%s/config", g_root);
    if (mkdir(cfg_dir, 0700) != 0)
        return 1;
    setenv("AIRY_HOME", g_root, 1);
    setenv("AIRY_CONFIG_DIR", cfg_dir, 1);
    snprintf(g_cfg, sizeof(g_cfg), "%s/model.yaml", cfg_dir);
    snprintf(g_store, sizeof(g_store), "%s/llm_providers.json", cfg_dir);
    snprintf(g_secrets, sizeof(g_secrets), "%s/secrets.env", cfg_dir);
    return put_file(g_cfg, kCfg);
}

static void check_saved_store(void)
{
    const char *txt = slurp(g_store);
    cJSON *doc = cJSON_Parse(txt);
    cJSON *parr = doc ? cJSON_GetObjectItem(doc, "providers") : NULL;
    cJSON *e0 = parr && cJSON_IsArray(parr) ? cJSON_GetArrayItem(parr, 0) : NULL;
    cJSON *eid_it = e0 ? cJSON_GetObjectItem(e0, "id") : NULL;
    const char *eid = cJSON_IsString(eid_it) ? eid_it->valuestring : NULL;
    check_str("store.has_pb", eid, "pb");
    cJSON_Delete(doc);
    check_has("store.has_env_ref", txt, "AIRY_DESKTOP_PB_");
    check_int("store.no_plaintext_key", txt && strstr(txt, "sk-test-1234") ? 1 : 0, 0);
    const char *sec = slurp(g_secrets);
    check_has("secrets.has_key", sec, "AIRY_DESKTOP_PB_");
    check_has("secrets.has_value", sec, "sk-test-1234");
    struct stat st;
    check_int("secrets.stat", stat(g_secrets, &st), 0);
    check_int("secrets.mode0600", (int)(st.st_mode & 0777), 0600);
}

static void test_save_initial(llm_service_t *svc, char *err, size_t ecap, char **out)
{
    cJSON *c = provider_req("pb", "openai", "https://example.invalid/v1/", "beta", "sk-test-1234");
    int rc = llm_prov_store_save(svc, c, out, err, ecap);
    cJSON_Delete(c);
    check_int("save.rc", rc, 0);
    if (rc != 0)
        printf("    save.err=%s\n", err);
    check_has("save.result", *out, "\"saved\":true");
    check_has("save.result_id", *out, "\"id\":\"pb\"");
    check_has("save.normalized_url", *out, "https://example.invalid/v1\"");
    free(*out);
    *out = NULL;
    check_int("save.registry_beta",
              provider_registry_find(svc->registry, "beta") != NULL ? 1 : 0, 1);
    const provider_t *p = provider_registry_find(svc->registry, "beta");
    check_int("save.owner_pb", (p && p->name && strcmp(p->name, "pb") == 0) ? 1 : 0, 1);
    char *lj = llm_service_list_models(svc);
    check_has("save.list_beta", lj ? lj : "", "\"beta\"");
    free(lj);
    check_saved_store();
}

static void test_update(llm_service_t *svc, char *err, size_t ecap, char **out)
{
    cJSON *c = provider_req("pb", "openai", "https://example.invalid/v1", "beta", NULL);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(c, "models"), cJSON_CreateString("beta2"));
    int rc = llm_prov_store_save(svc, c, out, err, ecap);
    cJSON_Delete(c);
    check_int("update.rc", rc, 0);
    if (rc != 0)
        printf("    update.err=%s\n", err);
    free(*out);
    *out = NULL;
    check_int("update.registry_beta2",
              provider_registry_find(svc->registry, "beta2") != NULL ? 1 : 0, 1);
    const char *sec = slurp(g_secrets);
    check_has("update.secret_kept", sec, "sk-test-1234");
}

static void test_invalid_args(llm_service_t *svc, char *err, size_t ecap, char **out)
{
    cJSON *c = provider_req("bad/id", "openai", "https://example.invalid/v1", "m-bad", "sk-1");
    int rc = llm_prov_store_save(svc, c, out, err, ecap);
    cJSON_Delete(c);
    check_int("invalid.id_rc", rc == AIRY_ERR_INVALID_PARAM, 1);
    check_has("invalid.id_reason", err, "provider id");

    c = provider_req("pc", "openai", "ftp://example.invalid/v1", "m-url", "sk-2");
    rc = llm_prov_store_save(svc, c, out, err, ecap);
    cJSON_Delete(c);
    check_int("invalid.url_rc", rc == AIRY_ERR_INVALID_PARAM, 1);

    c = provider_req("pc", "openai", "https://example.invalid/v1", "m-nokey", NULL);
    rc = llm_prov_store_save(svc, c, out, err, ecap);
    cJSON_Delete(c);
    check_int("invalid.nokey_rc", rc == AIRY_ERR_INVALID_PARAM, 1);
    check_has("invalid.nokey_reason", err, "apiKey is required");

    c = provider_req("pc", "openai", "https://example.invalid/v1", "alpha", "sk-3");
    rc = llm_prov_store_save(svc, c, out, err, ecap);
    cJSON_Delete(c);
    check_int("invalid.dup_model_rc", rc == AIRY_ERR_INVALID_PARAM, 1);
    check_has("invalid.dup_model_reason", err, "already served");
}

static void test_delete_flow(llm_service_t *svc, char *err, size_t ecap, char **out)
{
    int rc = llm_slots_set(svc, "t1f", "beta", err, ecap);
    check_int("slot.set", rc, 0);
    if (rc != 0)
        printf("    slot.err=%s\n", err);
    rc = llm_prov_store_delete(svc, "pb", out, err, ecap);
    check_int("delete.in_use_rc", rc == AIRY_ERR_INVALID_PARAM, 1);
    check_has("delete.in_use_reason", err, "in use by slot t1f");
    check_int("delete.in_use_still",
              provider_registry_find(svc->registry, "beta") != NULL ? 1 : 0, 1);
    rc = llm_slots_set(svc, "t1f", "alpha", err, ecap);
    check_int("slot.clear", rc, 0);

    rc = llm_prov_store_delete(svc, "pb", out, err, ecap);
    check_int("delete.rc", rc, 0);
    if (rc != 0)
        printf("    delete.err=%s\n", err);
    check_has("delete.result", *out, "\"deleted\":true");
    check_has("delete.result_id", *out, "\"provider_id\":\"pb\"");
    free(*out);
    *out = NULL;
    check_int("delete.registry_gone",
              provider_registry_find(svc->registry, "beta") == NULL ? 1 : 0, 1);
    const char *sec = slurp(g_secrets);
    check_int("delete.secret_removed", sec && strstr(sec, "sk-test-1234") ? 1 : 0, 0);
    const char *txt = slurp(g_store);
    check_has("delete.tombstone", txt, "\"deleted\"");
    check_has("delete.tombstone_pb", txt, "\"pb\"");

    rc = llm_prov_store_delete(svc, "pa", out, err, ecap);
    check_int("delete.default_rc", rc == AIRY_ERR_INVALID_PARAM, 1);
    check_has("delete.default_reason", err, "default_model");

    rc = llm_prov_store_delete(svc, "model-solo", out, err, ecap);
    check_int("delete.listid_rc", rc, 0);
    if (rc != 0)
        printf("    delete.listid.err=%s\n", err);
    check_has("delete.listid_target", *out, "\"provider_id\":\"psolo\"");
    free(*out);
    *out = NULL;
    check_int("delete.solo_gone",
              provider_registry_find(svc->registry, "solo") == NULL ? 1 : 0, 1);
}

static void test_restart(void)
{
    llm_service_t *svc2 = llm_service_create(g_cfg);
    if (!svc2) {
        printf("    FAIL: service recreate returned NULL\n");
        check_int("restart.create", 1, 0);
        return;
    }
    check_int("restart.alpha_kept",
              provider_registry_find(svc2->registry, "alpha") != NULL ? 1 : 0, 1);
    check_int("restart.psolo_tombstoned",
              provider_registry_find(svc2->registry, "solo") == NULL ? 1 : 0, 1);
    check_int("restart.pb_gone",
              provider_registry_find(svc2->registry, "beta") == NULL ? 1 : 0, 1);
    char *lj = llm_service_list_models(svc2);
    check_has("restart.list_alpha", lj ? lj : "", "\"alpha\"");
    check_int("restart.list_no_solo", lj && strstr(lj, "\"solo\"") ? 1 : 0, 0);
    check_int("restart.list_no_beta", lj && strstr(lj, "\"beta\"") ? 1 : 0, 0);
    free(lj);
    llm_service_destroy(svc2);
}

int main(void)
{
    printf("running desktop provider store (g7) regression\n");

    char cfg_dir[256];
    if (setup_env(cfg_dir, sizeof(cfg_dir)) != 0)
        return 1;
    llm_service_t *svc = llm_service_create(g_cfg);
    if (!svc) {
        printf("    FAIL: service create returned NULL\n");
        return 1;
    }

    char err[256];
    char *out = NULL;
    test_save_initial(svc, err, sizeof(err), &out);
    test_update(svc, err, sizeof(err), &out);
    test_invalid_args(svc, err, sizeof(err), &out);
    test_delete_flow(svc, err, sizeof(err), &out);
    llm_service_destroy(svc);
    test_restart();

    printf("  %d checks, %d failures\n", test_count, fail_count);
    if (fail_count == 0)
        printf("PASS\n");
    return fail_count == 0 ? 0 : 1;
}
