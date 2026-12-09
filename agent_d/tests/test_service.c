// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_service.c
 * @brief Agent 服务单元测试
 */

#include "service/agent_service.h"
#include "service/agent_child_internal.h" /* 0.1.21 P2: binary_path 白盒 */
#include "service/service.h"

#include "airy_memory.h"
#include "platform.h"

#include <assert.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h> /* chmod/mkdir（§45.19 A1 binary_path 受控根测试） */
#include <unistd.h>   /* fork/pipe/dup2 */

static void test_create_destroy(void)
{
    printf("  test_create_destroy...\n");

    agent_service_t *svc = agent_service_create(0);
    assert(svc != NULL);
    assert(agent_service_count(svc) == 0);

    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_spawn_and_list(void)
{
    printf("  test_spawn_and_list...\n");

    agent_service_t *svc = agent_service_create(16);
    assert(svc != NULL);

    const char *spec = "{\"type\":\"echo\",\"model\":\"gpt-4\"}";
    char *agent_id = NULL;
    int ret = agent_service_spawn(svc, spec, &agent_id);
    assert(ret == AIRY_SUCCESS);
    assert(agent_id != NULL);
    assert(strlen(agent_id) == 32);

    assert(agent_service_count(svc) == 1);

    char **ids = NULL;
    size_t count = 0;
    ret = agent_service_list(svc, &ids, &count);
    assert(ret == AIRY_SUCCESS);
    assert(count == 1);
    assert(ids != NULL);
    assert(ids[0] != NULL);
    assert(strcmp(ids[0], agent_id) == 0);

    agent_service_list_free(ids, count);
    AIRY_FREE(agent_id);

    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_terminate(void)
{
    printf("  test_terminate...\n");

    agent_service_t *svc = agent_service_create(8);
    assert(svc != NULL);

    char *agent_id = NULL;
    int ret = agent_service_spawn(svc, "{\"type\":\"worker\"}", &agent_id);
    assert(ret == AIRY_SUCCESS);
    assert(agent_id != NULL);

    ret = agent_service_terminate(svc, agent_id);
    assert(ret == AIRY_SUCCESS);

    /* 0.1.21 D5：count 与 list 同为「在册 RUNNING」，terminate 后归零 */
    assert(agent_service_count(svc) == 0);

    char *out_output = NULL;
    ret = agent_service_invoke(svc, agent_id, "ping", 4, NULL, NULL, NULL, NULL, 0, NULL, &out_output);
    assert(ret != AIRY_SUCCESS);
    assert(out_output != NULL);
    assert(strstr(out_output, "error") != NULL);
    AIRY_FREE(out_output);

    AIRY_FREE(agent_id);
    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_invoke(void)
{
    printf("  test_invoke...\n");

    agent_service_t *svc = agent_service_create(8);
    assert(svc != NULL);

    char *agent_id = NULL;
    int ret = agent_service_spawn(svc, "{\"type\":\"echo\"}", &agent_id);
    assert(ret == AIRY_SUCCESS);
    assert(agent_id != NULL);

    char *out_output = NULL;
    /* P0-2: in AIRY_AGENT_NO_SPAWN mode there is no child process; invoke
     * must return a clear error rather than an "invocation processed" fake
     * success */
    ret = agent_service_invoke(svc, agent_id, "hello", 5, NULL, NULL, NULL, NULL, 0, NULL,
                               &out_output);
    assert(ret != AIRY_SUCCESS);
    assert(out_output != NULL);
    assert(strstr(out_output, "error") != NULL);

    AIRY_FREE(out_output);
    AIRY_FREE(agent_id);
    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_invoke_nonexistent(void)
{
    printf("  test_invoke_nonexistent...\n");

    agent_service_t *svc = agent_service_create(8);
    assert(svc != NULL);

    char *out_output = NULL;
    int ret = agent_service_invoke(svc, "nonexistent_agent_id", "hi", 2, NULL, NULL, NULL, NULL, 0, NULL,
                                   &out_output);
    assert(ret == AIRY_ERR_NOT_FOUND);
    assert(out_output != NULL);
    assert(strstr(out_output, "Agent not found") != NULL);
    AIRY_FREE(out_output);

    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_terminate_nonexistent(void)
{
    printf("  test_terminate_nonexistent...\n");

    agent_service_t *svc = agent_service_create(8);
    assert(svc != NULL);

    int ret = agent_service_terminate(svc, "nonexistent_agent_id");
    assert(ret == AIRY_ERR_NOT_FOUND);

    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_capacity_limit(void)
{
    printf("  test_capacity_limit...\n");

    agent_service_t *svc = agent_service_create(2);
    assert(svc != NULL);

    char *r1 = NULL, *r2 = NULL, *r3 = NULL;
    int sprc1 = agent_service_spawn(svc, "{\"n\":1}", &r1);
    assert(sprc1 == AIRY_SUCCESS);
    int sprc2 = agent_service_spawn(svc, "{\"n\":2}", &r2);
    assert(sprc2 == AIRY_SUCCESS);

    int ret = agent_service_spawn(svc, "{\"n\":3}", &r3);
    assert(ret != AIRY_SUCCESS);
    assert(r3 == NULL);

    AIRY_FREE(r1);
    AIRY_FREE(r2);

    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_spawn_after_terminate(void)
{
    printf("  test_spawn_after_terminate...\n");

    /* The implementation does not compact the array (terminate only sets
     * status=3), so max_agents=3 allows spawning again after termination:
     * spawn 2 (running=2), terminate 1 (running=1), spawn 1 (running=2) must
     * succeed。0.1.21 D5 起 count 只统计 RUNNING。 */
    agent_service_t *svc = agent_service_create(3);
    assert(svc != NULL);

    char *r1 = NULL, *r2 = NULL;
    assert(agent_service_spawn(svc, "{\"n\":1}", &r1) == AIRY_SUCCESS);
    assert(agent_service_spawn(svc, "{\"n\":2}", &r2) == AIRY_SUCCESS);
    assert(agent_service_count(svc) == 2);

    assert(agent_service_terminate(svc, r1) == AIRY_SUCCESS);
    assert(agent_service_count(svc) == 1);

    char *r3 = NULL;
    int ret = agent_service_spawn(svc, "{\"n\":3}", &r3);
    assert(ret == AIRY_SUCCESS);
    assert(r3 != NULL);
    assert(agent_service_count(svc) == 2);

    char *out_output = NULL;
    int irc = agent_service_invoke(svc, r2, "hi", 2, NULL, NULL, NULL, NULL, 0, NULL, &out_output);
    assert(irc != AIRY_SUCCESS);
    AIRY_FREE(out_output);

    AIRY_FREE(r1);
    AIRY_FREE(r2);
    AIRY_FREE(r3);
    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void *invoke_cancel_thread(void *arg)
{
    airy_sleep_ms(150);
    airy_cancel_token_cancel((airy_cancel_token_t *)arg);
    return NULL;
}

static void test_invoke_cancel(void)
{
    printf("  test_invoke_cancel...\n");

    agent_service_t *svc = agent_service_create(8);
    assert(svc != NULL);

    char *agent_id = NULL;
    int ret = agent_service_spawn(svc, "{\"type\":\"block\"}", &agent_id);
    assert(ret == AIRY_SUCCESS && agent_id != NULL);

    int in_pipe[2], out_pipe[2];
    int rp1 = pipe(in_pipe), rp2 = pipe(out_pipe);
    assert(rp1 == 0 && rp2 == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        setpgid(0, 0);
        char buf[64];
        ssize_t _rd = read(STDIN_FILENO, buf, sizeof(buf));
        (void)_rd;
        airy_sleep_ms(30000);
        _exit(0);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    agent_entry_internal_t *agent = NULL;
    for (size_t i = 0; i < svc->agent_count; i++) {
        if (strcmp(svc->agents[i].agent_id, agent_id) == 0) {
            agent = &svc->agents[i];
            break;
        }
    }
    assert(agent != NULL);
    agent->child_pid = pid;
    agent->stdin_fd = in_pipe[1];
    agent->stdout_fd = out_pipe[0];
    agent->status = AGENT_STATUS_RUNNING;
    agent->last_active = (uint64_t)time(NULL);

    airy_cancel_token_t token;
    int irc = airy_cancel_token_init(&token);
    assert(irc == 0);
    airy_thread_t th;
    int tcr = airy_platform_thread_create(&th, invoke_cancel_thread, &token);
    assert(tcr == 0);

    char *out_output = NULL;
    ret = agent_service_invoke(svc, agent_id, "ping", 4, NULL, NULL, NULL, NULL, 0, &token, &out_output);
    int jrc = airy_platform_thread_join(th, NULL);
    assert(jrc == 0);

    assert(ret == AIRY_ERR_CANCELED);
    assert(out_output != NULL);
    assert(strstr(out_output, "aborted") != NULL);
    assert(agent->child_pid <= 0);

    AIRY_FREE(out_output);
    AIRY_FREE(agent_id);
    airy_cancel_token_destroy(&token);
    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void *session_cancel_thread(void *arg)
{
    agent_service_t *svc = (agent_service_t *)arg;
    airy_sleep_ms(150);
    int rc = agent_service_invoke_cancel(svc, "req-session-1");
    assert(rc == AIRY_SUCCESS);
    return NULL;
}

static void test_invoke_session_cancel(void)
{
    printf("  test_invoke_session_cancel...\n");

    agent_service_t *svc = agent_service_create(8);
    assert(svc != NULL);

    char *agent_id = NULL;
    int ret = agent_service_spawn(svc, "{\"type\":\"block\"}", &agent_id);
    assert(ret == AIRY_SUCCESS && agent_id != NULL);

    int in_pipe[2], out_pipe[2];
    int rp1 = pipe(in_pipe), rp2 = pipe(out_pipe);
    assert(rp1 == 0 && rp2 == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        setpgid(0, 0);
        char buf[64];
        ssize_t _rd = read(STDIN_FILENO, buf, sizeof(buf));
        (void)_rd;
        airy_sleep_ms(30000);
        _exit(0);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    agent_entry_internal_t *agent = NULL;
    for (size_t i = 0; i < svc->agent_count; i++) {
        if (strcmp(svc->agents[i].agent_id, agent_id) == 0) {
            agent = &svc->agents[i];
            break;
        }
    }
    assert(agent != NULL);
    agent->child_pid = pid;
    agent->stdin_fd = in_pipe[1];
    agent->stdout_fd = out_pipe[0];
    agent->status = AGENT_STATUS_RUNNING;
    agent->last_active = (uint64_t)time(NULL);

    airy_cancel_token_t *token = NULL;
    ret = agent_service_invoke_begin(svc, "req-session-1", &token);
    assert(ret == AIRY_SUCCESS && token != NULL);

    airy_thread_t th;
    int tcr = airy_platform_thread_create(&th, session_cancel_thread, svc);
    assert(tcr == 0);

    char *out_output = NULL;
    ret = agent_service_invoke(svc, agent_id, "ping", 4, NULL, NULL, NULL, NULL, 0, token, &out_output);
    int jrc = airy_platform_thread_join(th, NULL);
    assert(jrc == 0);

    assert(ret == AIRY_ERR_CANCELED);
    assert(out_output != NULL);
    assert(strstr(out_output, "aborted") != NULL);

    agent_service_invoke_end(svc, "req-session-1");
    agent_service_invoke_end(svc, "req-session-1");

    assert(agent_service_invoke_cancel(svc, "req-session-1") == AIRY_ERR_NOT_FOUND);

    AIRY_FREE(out_output);
    AIRY_FREE(agent_id);
    agent_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_invoke_session_capacity(void)
{
    printf("  test_invoke_session_capacity...\n");

    agent_service_t *svc = agent_service_create(8);
    assert(svc != NULL);

    airy_cancel_token_t *tokens[AGENT_INVOKE_SESSIONS_MAX];
    char rid[64];
    for (size_t i = 0; i < AGENT_INVOKE_SESSIONS_MAX; i++) {
        snprintf(rid, sizeof(rid), "req-cap-%zu", i);
        int rc = agent_service_invoke_begin(svc, rid, &tokens[i]);
        assert(rc == AIRY_SUCCESS && tokens[i] != NULL);
    }

    airy_cancel_token_t *overflow = NULL;
    int rc = agent_service_invoke_begin(svc, "req-cap-overflow", &overflow);
    assert(rc == AIRY_ERR_BUSY && overflow == NULL);

    agent_service_invoke_end(svc, "req-cap-0");
    airy_cancel_token_t *t2 = NULL;
    rc = agent_service_invoke_begin(svc, "req-cap-overflow", &t2);
    assert(rc == AIRY_SUCCESS && t2 != NULL);
    agent_service_invoke_end(svc, "req-cap-overflow");

    for (size_t i = 0; i < AGENT_INVOKE_SESSIONS_MAX; i++) {
        snprintf(rid, sizeof(rid), "req-cap-%zu", i);
        agent_service_invoke_end(svc, rid);
    }

    agent_service_destroy(svc);
    printf("    PASSED\n");
}

/* 0.1.21 P2 + §45.19 A1：远端可控 binary_path 的执行路径约束——绝对路径 +
 * 常规文件 + 可执行，且 POSIX 下必须落在 AIRY_RUST_AGENT_DIR 内（realpath
 * 消解 ".." 与符号链接，根后紧跟分隔符边界）；根未配置 fail-closed。 */
static void test_bin_path_admissible(void)
{
    printf("  test_bin_path_admissible...\n");

    unsetenv("AIRY_RUST_AGENT_DIR");
    assert(!agent_bin_path_admissible(NULL));
    assert(!agent_bin_path_admissible(""));
    assert(!agent_bin_path_admissible("relative_agent"));         /* 相对路径拒绝 */
    assert(!agent_bin_path_admissible("/nonexistent/agent_bin")); /* 不存在拒绝 */
    assert(!agent_bin_path_admissible("/tmp"));                   /* 目录拒绝 */
    assert(!agent_bin_path_admissible("/bin/sh"));                /* 根未配置：fail-closed */

    /* 受控根内：mkdtemp 目录 + 可执行常规文件放行；根外可执行文件拒绝 */
    char root[256];
    snprintf(root, sizeof(root), "/tmp/airy_bin_root_XXXXXX");
    assert(mkdtemp(root) != NULL);
    char inside[512];
    snprintf(inside, sizeof(inside), "%s/ok_agent", root);
    FILE *f = fopen(inside, "w");
    assert(f != NULL);
    assert(fputs("#!/bin/sh\n", f) >= 0);
    fclose(f);
    assert(chmod(inside, 0755) == 0);

    setenv("AIRY_RUST_AGENT_DIR", root, 1);
    assert(agent_bin_path_admissible(inside));
    assert(!agent_bin_path_admissible("/bin/sh"));

    /* 词法在根内、realpath 落到根外（符号链接）：拒绝 */
    char link[512];
    snprintf(link, sizeof(link), "%s/sh_link", root);
    assert(symlink("/bin/sh", link) == 0);
    assert(!agent_bin_path_admissible(link));

    /* 词法带 ".." 但 realpath 仍在根内：放行（按消解后的真实路径判定） */
    const char *base = strrchr(root, '/');
    assert(base != NULL);
    char dotted[600];
    snprintf(dotted, sizeof(dotted), "%s/../%s/ok_agent", root, base + 1);
    assert(agent_bin_path_admissible(dotted));

    /* 分隔符边界：<root>_evil/ok_agent 不得冒充根 */
    char evil_dir[512];
    snprintf(evil_dir, sizeof(evil_dir), "%s_evil", root);
    assert(mkdir(evil_dir, 0755) == 0);
    char evil_bin[600];
    snprintf(evil_bin, sizeof(evil_bin), "%s/ok_agent", evil_dir);
    assert(rename(inside, evil_bin) == 0);
    assert(!agent_bin_path_admissible(evil_bin));
    assert(rename(evil_bin, inside) == 0);

    unsetenv("AIRY_RUST_AGENT_DIR");
    remove(inside);
    remove(link);
    rmdir(evil_dir);
    rmdir(root);
    printf("    PASSED\n");
}

/* 0.1.21 P2：role 是逻辑角色名，不得携带路径语义（防拼出 agent_dir
 * 之外的路径再借 binary_path 校验执行任意可执行文件）。 */
static void test_spec_role_admissible(void)
{
    printf("  test_spec_role_admissible...\n");

    setenv("AIRY_RUST_AGENT_DIR", "/opt/agents", 1);
    char path[256];

    agent_spec_rust_bin("{\"role\":\"worker-01\"}", path, sizeof(path));
    assert(strcmp(path, "/opt/agents/worker-01_agent") == 0);

    /* 路径穿越/分隔符：回落 unknown，不能拼出 dir 之外 */
    agent_spec_rust_bin("{\"role\":\"../evil\"}", path, sizeof(path));
    assert(strcmp(path, "/opt/agents/unknown_agent") == 0);
    agent_spec_rust_bin("{\"role\":\"a/b\"}", path, sizeof(path));
    assert(strcmp(path, "/opt/agents/unknown_agent") == 0);

    /* 63 字符合法，64 字符拒绝 */
    char role[65];
    char spec[128];
    char want[256];
    memset(role, 'a', 63);
    role[63] = '\0';
    snprintf(spec, sizeof(spec), "{\"role\":\"%s\"}", role);
    agent_spec_rust_bin(spec, path, sizeof(path));
    snprintf(want, sizeof(want), "/opt/agents/%s_agent", role);
    assert(strcmp(path, want) == 0);

    memset(role, 'a', 64);
    role[64] = '\0';
    snprintf(spec, sizeof(spec), "{\"role\":\"%s\"}", role);
    agent_spec_rust_bin(spec, path, sizeof(path));
    assert(strcmp(path, "/opt/agents/unknown_agent") == 0);

    /* binary_path 优先，且不因 role 非法被牵连 */
    agent_spec_rust_bin("{\"binary_path\":\"/bin/sh\",\"role\":\"../evil\"}", path, sizeof(path));
    assert(strcmp(path, "/bin/sh") == 0);

    unsetenv("AIRY_RUST_AGENT_DIR");
    printf("    PASSED\n");
}

/* ========== main ========== */
int main(void)
{
    /* P0-2: unit tests use the deterministic mode — real Python child
     * processes must not be forked; verifies the service state machine and
     * the new "no-child invoke returns a clear error" contract. */
    setenv("AIRY_AGENT_NO_SPAWN", "1", 1);

    printf("=== Agent Service Unit Tests ===\n");
    test_create_destroy();
    test_bin_path_admissible();
    test_spec_role_admissible();
    test_spawn_and_list();
    test_terminate();
    test_invoke();
    test_invoke_nonexistent();
    test_terminate_nonexistent();
    test_capacity_limit();
    test_spawn_after_terminate();

    test_invoke_cancel();

    test_invoke_session_cancel();
    test_invoke_session_capacity();
    printf("=== All tests PASSED ===\n");
    return 0;
}
