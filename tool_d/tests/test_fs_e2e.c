// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_fs_e2e.c
 * @brief 认知层→执行层端到端文件增删改查（2.4.4，coding 场景）。
 *
 * 模拟 Agent coding 会话中的决策序列，通过 tool_service_execute 走完整
 * 执行链路（ACL 授权 → Cupolas 安全审批 → sandbox → executor → builtin），
 * 验证 fs_write / fs_read / fs_edit / fs_glob / fs_grep / fs_list /
 * fs_delete 在真实文件系统上的增删改查闭环，并覆盖 fail-closed 安全语义。
 *
 * 覆盖：
 *   1. 创建：fs_write 写入 C 源码（coding 场景）
 *   2. 读取：fs_read 内容与写入一致
 *   3. 编辑：fs_edit 精确替换修复 bug（return 0 -> EXIT_SUCCESS）
 *   4. 复核：fs_read 确认修改生效
 *   5. 定位：fs_glob 按模式定位项目文件
 *   6. 搜索：fs_grep 内容检索命中关键字
 *   7. 列表：fs_list 目录清单包含目标文件
 *   8. 删除：fs_delete 清理临时文件
 *   9. 确认：fs_read 返回 NOT_FOUND（删除真实生效）
 *  10. 安全：未授权 agent 调用被 fail-closed 拒绝
 *  11. 未知工具：返回 TOOL_NOT_FOUND
 *  12. 参数缺失：返回 TOOL_VALIDATION
 *  13. 路径契约：相对路径以 tool_d workspace 锚定，回执回显绝对路径（#4）
 *  14. 父目录自建：fs_write 默认递归创建缺失父目录，可 create_dirs=0 关闭（#3）
 *
 * @note 不使用 assert() 执行副作用操作：Release 构建定义 NDEBUG，会把
 *       assert(expr) 展开为 ((void)0)，导致副作用表达式不执行。所有
 *       检查使用 CHECK（abort 版，任意构建类型下都执行）。详见
 *       project_memory.md 的 assert/NDEBUG heisenbug 教训。
 */

#include "tool_service.h"
#include "daemon_security.h"
#include "error.h"
#include "err_class.h"

#include <cjson/cJSON.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#define E2E_MKDIR(p) mkdir((p), 0700)
#define E2E_RMDIR(p) rmdir(p)
#define E2E_SETENV(k, v) setenv((k), (v), 1)
#else
#include <direct.h>
#include <process.h>
#define E2E_MKDIR(p) _mkdir(p)
#define E2E_RMDIR(p) _rmdir(p)
#define E2E_SETENV(k, v) _putenv_s((k), (v))
#endif

#ifndef CHECK
#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,       \
                    __LINE__, #cond);                                      \
            abort();                                                       \
        }                                                                  \
    } while (0)
#endif

/* CI-2：PID 隔离，避免 ctest -j 并行互踩 */
static char g_e2e_dir[256];
static char g_e2e_file[256];
#define E2E_DIR  g_e2e_dir
#define E2E_FILE g_e2e_file

/* P-I：夹具自带安装根。daemon_security_init() 在 config=NULL 时把审计路径
 * 回落 $AIRY_HOME/data/agentrt/logs/daemon_audit.log；此前未设 AIRY_HOME，
 * 用例事件直写宿主 ~/.airymaxrt，真实审计日志被测试数据污染。须在任何
 * airy_* 调用之前设置：路径系统首次解析即缓存结果，事后设置不生效。 */
static char g_home[512];

static int e2e_mkdir(const char *path)
{
    return (E2E_MKDIR(path) != 0 && errno != EEXIST) ? -1 : 0;
}

static int e2e_home_init(void)
{
    const char *base = getenv("TMPDIR");
    char dir[600];

    if (!base || base[0] == '\0')
        base = getenv("TEMP");
    if (!base || base[0] == '\0')
        base = "/tmp";
    snprintf(g_home, sizeof(g_home), "%s/airy_it_fs_e2e_%d", base, (int)getpid());
    if (e2e_mkdir(g_home) != 0)
        return -1;
    snprintf(dir, sizeof(dir), "%s/data", g_home);
    if (e2e_mkdir(dir) != 0)
        return -1;
    snprintf(dir, sizeof(dir), "%s/data/agentrt", g_home);
    if (e2e_mkdir(dir) != 0)
        return -1;
    snprintf(dir, sizeof(dir), "%s/data/agentrt/logs", g_home);
    if (e2e_mkdir(dir) != 0)
        return -1;
    return E2E_SETENV("AIRY_HOME", g_home) == 0 ? 0 : -1;
}

static void e2e_home_clean(void)
{
    char dir[600];

    snprintf(dir, sizeof(dir), "%s/data/agentrt/logs/daemon_audit.log", g_home);
    remove(dir);
    snprintf(dir, sizeof(dir), "%s/data/agentrt/logs", g_home);
    E2E_RMDIR(dir);
    snprintf(dir, sizeof(dir), "%s/data/agentrt", g_home);
    E2E_RMDIR(dir);
    snprintf(dir, sizeof(dir), "%s/data", g_home);
    E2E_RMDIR(dir);
    E2E_RMDIR(g_home);
}

/* coding 场景：Agent 创建的一个 C 源文件 */
static const char kSource[] =
    "#include <stdio.h>\n"
    "#include <stdlib.h>\n"
    "\n"
    "int main(void)\n"
    "{\n"
    "    printf(\"hello airymax\\n\");\n"
    "    return 0;\n"
    "}\n";

static const char *kEditOld = "return 0;";
static const char *kEditNew = "return EXIT_SUCCESS;";

static int g_checks = 0;
static int g_fails = 0;

#define TEST(cond, name)                          \
    do {                                          \
        g_checks++;                               \
        if (cond) {                               \
            printf("  [PASS] %s\n", name);        \
        } else {                                  \
            g_fails++;                            \
            printf("  [FAIL] %s (%s:%d)\n", name, \
                   __FILE__, __LINE__);           \
        }                                         \
    } while (0)

/* 走 tool_service_execute 完整链路执行工具；params 为 cJSON 对象，
 * 自动序列化（字符串转义由 cJSON 处理）。返回值与 res 均由调用者处理。 */
static tool_result_t *run_tool(tool_service_t *svc, const char *tool_id,
                               const char *agent_id, cJSON *params, int *ret)
{
    char *json = cJSON_PrintUnformatted(params);
    CHECK(json != NULL);

    tool_execute_request_t req;
    memset(&req, 0, sizeof(req));
    req.tool_id = tool_id;
    req.params_json = json;
    req.agent_id = agent_id;

    tool_result_t *res = NULL;
    *ret = tool_service_execute(svc, &req, &res);
    free(json);
    return res;
}

/* 单路径工具调用：建参数、执行、释放参数，返回回执与状态码。 */
static tool_result_t *run_path(tool_service_t *svc, const char *tool_id, const char *path, int *ret)
{
    cJSON *p = cJSON_CreateObject();
    tool_result_t *res;

    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", path);
    res = run_tool(svc, tool_id, "tool_d", p, ret);
    cJSON_Delete(p);
    return res;
}

/* 回显工具回执并释放。 */
static void res_dump(const char *tool_id, tool_result_t *res)
{
    if (!res)
        return;
    printf("    %s -> %s\n", tool_id, res->output ? res->output : "(no output)");
    tool_result_free(res);
}

/* 1. 创建：认知层决策"写入源码文件" → fs_write */
static void crud_write(tool_service_t *svc)
{
    cJSON *p = cJSON_CreateObject();
    int ret = -999;
    tool_result_t *res;

    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", E2E_FILE);
    cJSON_AddStringToObject(p, "content", kSource);
    res = run_tool(svc, "fs_write", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == 0 && res && res->err_code == 0, "fs_write 创建 main.c");
    res_dump("fs_write", res);
}

/* 2. 读取：认知层决策"读回验证" → fs_read */
static void crud_read(tool_service_t *svc)
{
    int ret = -999;
    tool_result_t *res = run_path(svc, "fs_read", E2E_FILE, &ret);

    TEST(ret == 0 && res && res->err_code == 0 && res->output && strcmp(res->output, kSource) == 0,
         "fs_read 内容与写入一致");
    if (res)
        tool_result_free(res);
}

/* 3. 编辑：认知层决策"修复 return 0 的遗留写法" → fs_edit */
static void crud_edit(tool_service_t *svc)
{
    cJSON *p = cJSON_CreateObject();
    int ret = -999;
    tool_result_t *res;

    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", E2E_FILE);
    cJSON_AddStringToObject(p, "old", kEditOld);
    cJSON_AddStringToObject(p, "new", kEditNew);
    res = run_tool(svc, "fs_edit", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == 0 && res && res->err_code == 0, "fs_edit 精确替换生效");
    res_dump("fs_edit", res);
}

/* 4. 复核：fs_read 确认修改已落地 */
static void crud_verify(tool_service_t *svc)
{
    int ret = -999;
    tool_result_t *res = run_path(svc, "fs_read", E2E_FILE, &ret);

    TEST(ret == 0 && res && res->err_code == 0 && res->output &&
             strstr(res->output, kEditNew) != NULL && strstr(res->output, kEditOld) == NULL,
         "fs_read 复核：EXIT_SUCCESS 生效且 return 0 已替换");
    if (res)
        tool_result_free(res);
}

/* 5. 定位：fs_glob 按模式查找项目文件 */
static void crud_glob(tool_service_t *svc)
{
    cJSON *p = cJSON_CreateObject();
    int ret = -999;
    tool_result_t *res;

    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "pattern", "*.c");
    cJSON_AddStringToObject(p, "base", E2E_DIR);
    res = run_tool(svc, "fs_glob", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == 0 && res && res->err_code == 0 && res->output &&
             strstr(res->output, "main.c") != NULL,
         "fs_glob 定位到 main.c");
    res_dump("fs_glob", res);
}

/* 6. 搜索：fs_grep 内容检索命中关键字 */
static void crud_grep(tool_service_t *svc)
{
    cJSON *p = cJSON_CreateObject();
    int ret = -999;
    tool_result_t *res;

    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "pattern", "hello airymax");
    cJSON_AddStringToObject(p, "path", E2E_DIR);
    res = run_tool(svc, "fs_grep", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == 0 && res && res->err_code == 0 && res->output &&
             strstr(res->output, "main.c") != NULL &&
             strstr(res->output, "hello airymax") != NULL,
         "fs_grep 命中 main.c 中的关键字");
    res_dump("fs_grep", res);
}

/* 7. 列表：fs_list 目录清单包含目标文件 */
static void crud_list(tool_service_t *svc)
{
    int ret = -999;
    tool_result_t *res = run_path(svc, "fs_list", E2E_DIR, &ret);

    TEST(ret == 0 && res && res->err_code == 0 && res->output &&
             strstr(res->output, "main.c") != NULL,
         "fs_list 目录清单包含 main.c");
    res_dump("fs_list", res);
}

/* 8. 删除：fs_delete 清理临时文件 */
static void crud_delete(tool_service_t *svc)
{
    int ret = -999;
    tool_result_t *res = run_path(svc, "fs_delete", E2E_FILE, &ret);

#ifndef _WIN32
    TEST(ret == 0 && res && res->err_code == 0 && access(E2E_FILE, F_OK) != 0,
         "fs_delete 文件真实删除");
#else
    TEST(ret == 0 && res && res->err_code == 0, "fs_delete 文件真实删除");
#endif
    res_dump("fs_delete", res);
}

/* 9. 确认：fs_read 返回 NOT_FOUND */
static void crud_gone(tool_service_t *svc)
{
    int ret = -999;
    tool_result_t *res = run_path(svc, "fs_read", E2E_FILE, &ret);

    TEST(ret == AIRY_ERR_NOT_FOUND, "fs_read 确认文件已不存在 (NOT_FOUND)");
    if (res)
        tool_result_free(res);
}

static void test_e2e_coding_crud(tool_service_t *svc)
{
    printf("\n[阶段 1] coding 场景文件增删改查（完整链路）\n");

    /* 0. 清理上次运行残留并重建测试目录 */
#ifndef _WIN32
    unlink(E2E_FILE);
    rmdir(E2E_DIR);
    CHECK(mkdir(E2E_DIR, 0755) == 0);
#endif

    crud_write(svc);
    crud_read(svc);
    crud_edit(svc);
    crud_verify(svc);
    crud_glob(svc);
    crud_grep(svc);
    crud_list(svc);
    crud_delete(svc);
    crud_gone(svc);
}

static void test_e2e_escape(tool_service_t *svc)
{
    printf("\n[阶段 5] workspace 围堵（T16 越界拒绝）\n");

    /* CI-2：PID 隔离，避免 ctest -j 并行互踩 */
    char escape_path[256];
    snprintf(escape_path, sizeof(escape_path), "/tmp/airy_e2e_escape_%d.txt", (int)getpid());

    /* 允许根：与沙箱解析口径一致（realpath 后逐字节比对） */
    char ws[4096];
#ifndef _WIN32
    CHECK(realpath(E2E_DIR, ws) != NULL);
#else
    snprintf(ws, sizeof(ws), "%s", E2E_DIR);
#endif

    /* 13. fs_write 越界绝对路径 → PERMISSION_DENIED（policy 类 + 允许根），
     *     且不得产生文件 */
    cJSON *p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", escape_path);
    cJSON_AddStringToObject(p, "content", "should not exist");
    int ret = -999;
    tool_result_t *res = run_tool(svc, "fs_write", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_PERMISSION_DENIED, "fs_write 越界绝对路径被拒绝");
    TEST(airy_err_class_of(ret) == AIRY_ERR_CLASS_POLICY, "越界拒绝归 policy 类 (N1/N3)");
    TEST(res && res->error && strstr(res->error, ws) != NULL,
         "越界拒绝文案回显允许根 (N3)");
    if (res) {
        printf("    fs_write -> %s\n", res->error ? res->error : "(no error)");
        tool_result_free(res);
    }
#ifndef _WIN32
    TEST(access(escape_path, F_OK) != 0, "越界写未产生文件 (DoD)");
#endif

    /* 13b. 越界嵌套路径默认建父目录：预检先于写系统调用，沙箱外目录不得出现 */
#ifndef _WIN32
    char escape_dir[256];
    char escape_nested[320];
    snprintf(escape_dir, sizeof(escape_dir), "/tmp/airy_e2e_escape_dir_%d", (int)getpid());
    snprintf(escape_nested, sizeof(escape_nested), "%s/sub/note.txt", escape_dir);
    p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", escape_nested);
    cJSON_AddStringToObject(p, "content", "should not exist");
    res = run_tool(svc, "fs_write", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_PERMISSION_DENIED, "越界嵌套路径被拒绝");
    TEST(access(escape_dir, F_OK) != 0, "预检先于写系统调用：沙箱外父目录未创建 (N3)");
    if (res) {
        tool_result_free(res);
    }
#endif

    /* 14. fs_write ".." 相对路径越界 → PERMISSION_DENIED */
    p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", "../airy_e2e_escape.txt");
    cJSON_AddStringToObject(p, "content", "should not exist");
    res = run_tool(svc, "fs_write", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_PERMISSION_DENIED, "fs_write \"..\" 相对越界被拒绝");
    if (res) {
        tool_result_free(res);
    }

    /* 15. fs_read 沙箱外文件 → PERMISSION_DENIED */
    p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", "/etc/passwd");
    res = run_tool(svc, "fs_read", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_PERMISSION_DENIED, "fs_read 沙箱外路径被拒绝");
    if (res) {
        tool_result_free(res);
    }

    /* 16. fs_delete workspace 根 → PERMISSION_DENIED（根守卫） */
    p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", E2E_DIR);
    res = run_tool(svc, "fs_delete", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_PERMISSION_DENIED, "fs_delete workspace 根被拒绝");
    if (res) {
        tool_result_free(res);
    }

    /* 17. fs_list 沙箱外目录 → PERMISSION_DENIED */
    p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", "/tmp");
    res = run_tool(svc, "fs_list", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_PERMISSION_DENIED, "fs_list 沙箱外目录被拒绝");
    if (res) {
        tool_result_free(res);
    }
}

static void test_e2e_fail_closed(tool_service_t *svc)
{
    printf("\n[阶段 2] fail-closed 安全语义\n");

    /* 10. 未授权 agent 调用 fs_read → 审批拒绝（EPERM） */
    cJSON *p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", E2E_FILE);
    int ret = -999;
    tool_result_t *res = run_tool(svc, "fs_read", "e2e_unauthorized", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_PERMISSION_DENIED, "未授权 agent 被 fail-closed 拒绝 (EPERM)");
    if (res) {
        tool_result_free(res);
    }
}

static void test_e2e_not_found(tool_service_t *svc)
{
    printf("\n[阶段 3] 工具注册表语义\n");

    /* 11. 未知工具 → TOOL_NOT_FOUND */
    cJSON *p = cJSON_CreateObject();
    CHECK(p != NULL);
    int ret = -999;
    tool_result_t *res = run_tool(svc, "no_such_tool", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_EXEC_NOT_FOUND, "未知工具返回 TOOL_NOT_FOUND");
    if (res) {
        tool_result_free(res);
    }
}

static void test_e2e_validation(tool_service_t *svc)
{
    printf("\n[阶段 4] 参数校验语义\n");

    /* 12. fs_read 缺 path 参数 → VALIDATION */
    cJSON *p = cJSON_CreateObject();
    CHECK(p != NULL);
    int ret = -999;
    tool_result_t *res = run_tool(svc, "fs_read", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_EXEC_VALIDATION, "缺少必填参数返回 TOOL_VALIDATION");
    if (res) {
        tool_result_free(res);
    }
}

/* 阶段 6：相对路径锚点契约与父目录自动创建（缺陷 #3/#4）。
 * 契约：fs_* 的相对路径以 tool_d workspace（AIRY_TOOL_SANDBOX_WORKSPACE）
 * 为解析基准，回执回显解析后的绝对路径；fs_write 默认递归创建缺失父目录。 */
static void test_e2e_path_contract(tool_service_t *svc)
{
    printf("\n[阶段 6] 相对路径锚点契约 + 父目录自动创建（#3/#4）\n");

    /* realpath 的 fortified 版本要求目标缓冲区不小于 PATH_MAX，否则
     * 直接以 buffer overflow 中止；故此处按 PATH_MAX(4096) 取齐。 */
    char ws[4096];
#ifndef _WIN32
    CHECK(realpath(E2E_DIR, ws) != NULL);
#else
    snprintf(ws, sizeof(ws), "%s", E2E_DIR);
#endif

    /* 18. 相对路径写入两级不存在的父目录：默认递归创建 + 回执绝对路径 */
    cJSON *p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", "nested/deep/note.txt");
    cJSON_AddStringToObject(p, "content", "anchor-contract\n");
    int ret = -999;
    tool_result_t *res = run_tool(svc, "fs_write", "tool_d", p, &ret);
    cJSON_Delete(p);

    char expect[640];
    snprintf(expect, sizeof(expect), "%s/nested/deep/note.txt", ws);
    TEST(ret == 0 && res && res->err_code == 0 && res->output &&
             strstr(res->output, expect) != NULL,
         "相对路径写入回执回显解析后的绝对路径 (#4)");
    if (res) {
        printf("    fs_write -> %s\n", res->output ? res->output : "(no output)");
        tool_result_free(res);
    }
#ifndef _WIN32
    TEST(access(expect, F_OK) == 0, "缺失父目录被递归创建且文件落盘 (#3)");
#endif

    /* 19. create_dirs=0：缺失父目录时写前预检拒绝（NOT_FOUND，防误建） */
    p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", "noauto/sub/deep.txt");
    cJSON_AddStringToObject(p, "content", "should not exist");
    cJSON_AddBoolToObject(p, "create_dirs", 0);
    res = run_tool(svc, "fs_write", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_NOT_FOUND, "create_dirs=0 时缺失父目录写入被拒绝 (#3/N3)");
    TEST(res && res->error && strstr(res->error, "create_dirs=false") != NULL,
         "create_dirs=0 拒绝文案给出可操作提示 (N3)");
    if (res) {
        printf("    fs_write -> %s\n", res->error ? res->error : "(no error)");
        tool_result_free(res);
    }
#ifndef _WIN32
    char blocked[640];
    snprintf(blocked, sizeof(blocked), "%s/noauto/sub/deep.txt", ws);
    TEST(access(blocked, F_OK) != 0, "create_dirs=0 未在磁盘产生文件 (DoD)");
#endif

    /* 20. create_dirs=0 + 父目录已存在：预检放行，写入照常成功 */
    p = cJSON_CreateObject();
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", "nested/deep/ok.txt");
    cJSON_AddStringToObject(p, "content", "existing-parent\n");
    cJSON_AddBoolToObject(p, "create_dirs", 0);
    res = run_tool(svc, "fs_write", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == 0 && res && res->err_code == 0, "create_dirs=0 且父目录存在时写入成功 (N3)");
    if (res) {
        tool_result_free(res);
    }
#ifndef _WIN32
    char okpath[640];
    snprintf(okpath, sizeof(okpath), "%s/nested/deep/ok.txt", ws);
    TEST(access(okpath, F_OK) == 0, "create_dirs=0 既有父目录目标落盘 (N3)");
#endif
}

/* P1-2：超过读入上限的文件必须拒绝编辑——截断后写回会静默损坏原文件。 */
static void test_e2e_oversize_edit(tool_service_t *svc)
{
    char big[256];
    snprintf(big, sizeof(big), "%s/big.txt", E2E_DIR);
    FILE *f = fopen(big, "wb");
    CHECK(f != NULL);
    static const char zeros[4096];
    for (int i = 0; i < (1024 * 1024 / 4096) + 16; i++)
        CHECK(fwrite(zeros, 1, sizeof(zeros), f) == sizeof(zeros));
    fclose(f);

    cJSON *p = cJSON_CreateObject();
    int ret = -999;
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "path", big);
    cJSON_AddStringToObject(p, "old", "x");
    cJSON_AddStringToObject(p, "new", "y");
    tool_result_t *res = run_tool(svc, "fs_edit", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == AIRY_ERR_INVALID_PARAM && res && res->err_code == AIRY_ERR_INVALID_PARAM,
         "fs_edit 拒绝超过 1MB 的文件");
    if (res)
        tool_result_free(res);
    remove(big);
}

/* B4-07：工作区内指向区外的符号链接不得被 fs_grep 跟随读取。 */
static void test_e2e_grep_symlink(tool_service_t *svc)
{
#ifndef _WIN32
    printf("\n[阶段 6] fs_grep 不跟随符号链接\n");
    char secret[256];
    char link[320];
    snprintf(secret, sizeof(secret), "/tmp/airy_e2e_grep_secret_%d", (int)getpid());
    FILE *f = fopen(secret, "wb");
    TEST(f != NULL, "创建工作区外目标文件");
    if (f) {
        fputs("SYMLINK_SECRET_MARKER\n", f);
        fclose(f);
    }
    snprintf(link, sizeof(link), "%s/passwd_link", E2E_DIR);
    unlink(link);
    TEST(symlink(secret, link) == 0, "创建指向工作区外的符号链接");

    cJSON *p = cJSON_CreateObject();
    int ret = -999;
    CHECK(p != NULL);
    cJSON_AddStringToObject(p, "pattern", "SYMLINK_SECRET");
    cJSON_AddStringToObject(p, "path", E2E_DIR);
    tool_result_t *res = run_tool(svc, "fs_grep", "tool_d", p, &ret);
    cJSON_Delete(p);
    TEST(ret == 0 && res &&
             (res->output == NULL ||
              strstr(res->output, "SYMLINK_SECRET_MARKER") == NULL) &&
             (res->error == NULL ||
              strstr(res->error, "SYMLINK_SECRET_MARKER") == NULL),
         "fs_grep 不读取符号链接目标正文");
    if (res)
        tool_result_free(res);
    unlink(link);
    unlink(secret);
#else
    (void)svc;
#endif
}

/* B4-09：写类工具成功后目录列表缓存必须失效，fs_list 不得返回写前快照。 */
static void test_e2e_list_cache_inv(tool_service_t *svc)
{
    char name[64];
    char full[256];
    snprintf(name, sizeof(name), "cache_inv_%d.txt", (int)getpid());
    snprintf(full, sizeof(full), "%s/%s", E2E_DIR, name);

    cJSON *l = cJSON_CreateObject();
    CHECK(l != NULL);
    cJSON_AddStringToObject(l, "path", E2E_DIR);
    int ret = -999;
    tool_result_t *res = run_tool(svc, "fs_list", "tool_d", l, &ret);
    TEST(ret == 0 && res && res->output && strstr(res->output, name) == NULL,
         "fs_list 首次结果不含待创建文件");
    if (res)
        tool_result_free(res);

    cJSON *w = cJSON_CreateObject();
    CHECK(w != NULL);
    cJSON_AddStringToObject(w, "path", full);
    cJSON_AddStringToObject(w, "content", "cache invalidation");
    res = run_tool(svc, "fs_write", "tool_d", w, &ret);
    cJSON_Delete(w);
    TEST(ret == 0 && res && tool_result_ok(res), "fs_write 创建缓存失效用例文件");
    if (res)
        tool_result_free(res);

    res = run_tool(svc, "fs_list", "tool_d", l, &ret);
    cJSON_Delete(l);
    TEST(ret == 0 && res && res->output && strstr(res->output, name) != NULL,
         "fs_write 后 fs_list 返回新文件而非旧缓存");
    if (res)
        tool_result_free(res);
}

int main(void)
{
    printf("=== t9/2.4.4: 认知层→执行层端到端（tool_service_execute 完整链路）===\n\n");

    /* CI-2：PID 隔离，避免 ctest -j 并行互踩 */
    snprintf(g_e2e_dir, sizeof(g_e2e_dir), "/tmp/airy_e2e_coding_%d", (int)getpid());
    snprintf(g_e2e_file, sizeof(g_e2e_file), "%s/main.c", g_e2e_dir);

    /* T16: 文件工具 workspace 围堵的沙箱根（先于任何工具调用设置） */
    setenv("AIRY_TOOL_SANDBOX_WORKSPACE", E2E_DIR, 1);

    /* P-I：审计事件只落临时安装根，须先于任何 airy_* 调用完成路径解析。 */
    if (e2e_home_init() != 0) {
        fprintf(stderr, "cannot create isolated AIRY_HOME\n");
        return 1;
    }

    /* 初始化安全域（fail-closed ACL 的宿主） */
    CHECK(daemon_security_init(NULL, NULL) == 0);

    /* 授权 coding 会话所需的全部文件工具 */
    static const char *kAuthorized[] = {
        "fs_read", "fs_write", "fs_edit", "fs_glob", "fs_grep", "fs_list", "fs_delete",
    };
    for (size_t i = 0; i < sizeof(kAuthorized) / sizeof(kAuthorized[0]); i++) {
        int ar = daemon_security_add_acl_rule("tool_d", kAuthorized[i], true);
        CHECK(ar == 0);
    }

    tool_service_t *svc = tool_service_create(NULL);
    CHECK(svc != NULL);

    test_e2e_coding_crud(svc);
    test_e2e_grep_symlink(svc);
    test_e2e_list_cache_inv(svc);
    test_e2e_escape(svc);
    test_e2e_fail_closed(svc);
    test_e2e_not_found(svc);
    test_e2e_validation(svc);
    test_e2e_path_contract(svc);
    test_e2e_oversize_edit(svc);

    tool_service_destroy(svc);

    e2e_home_clean();

    printf("\n=== 结果：%d/%d 通过 ===\n", g_checks - g_fails, g_checks);
    return g_fails == 0 ? 0 : 1;
}
