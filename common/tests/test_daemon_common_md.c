// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_daemon_common_md.c
 * @brief 方法分发器（Method Dispatcher）测试域：注册/路由/覆盖
 */

#include "test_daemon_common_internal.h"

/* ======================================================================== */
void test_md_create_destroy(void)
{
    printf("\n--- [MD] 创建与销毁 ---\n");

    method_dispatcher_t *disp = method_dispatcher_create(16);
    TEST_ASSERT_NOT_NULL(disp, "method_dispatcher_create(16) 成功");

    method_dispatcher_destroy(disp);
    TEST_ASSERT(1, "method_dispatcher_destroy 不崩溃");

    method_dispatcher_destroy(NULL);
    TEST_ASSERT(1, "destroy(NULL) 安全");
}

void test_md_register_and_dispatch(void)
{
    printf("\n--- [MD] 注册与分发 ---\n");

    g_dispatch_called = 0;
    g_dispatch_id = -1;

    method_dispatcher_t *disp = method_dispatcher_create(16);
    TEST_ASSERT_NOT_NULL(disp, "dispatcher创建成功");

    int ret = method_dispatcher_register(disp, "test_method", dummy_handler, NULL);
    TEST_ASSERT_EQ(ret, 0, "register 'test_method' 成功");

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "jsonrpc", "2.0");
    cJSON_AddStringToObject(req, "method", "test_method");
    cJSON_AddNumberToObject(req, "id", 42);
    cJSON_AddObjectToObject(req, "params");

    int dret = method_dispatcher_dispatch(disp, req, NULL, NULL);

    TEST_ASSERT_EQ(g_dispatch_called, 1, "handler被调用1次");
    TEST_ASSERT_EQ(g_dispatch_id, 42, "handler收到正确的id");

    cJSON_Delete(req);
    method_dispatcher_destroy(disp);
}

void test_md_not_found(void)
{
    printf("\n--- [MD] 未注册方法 ---\n");

    g_dispatch_called = 0;

    method_dispatcher_t *disp = method_dispatcher_create(16);
    method_dispatcher_register(disp, "existing_method", dummy_handler, NULL);

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "jsonrpc", "2.0");
    cJSON_AddStringToObject(req, "method", "nonexistent_method");
    cJSON_AddNumberToObject(req, "id", 99);

    int ret = method_dispatcher_dispatch(disp, req, NULL, NULL);
    TEST_ASSERT_EQ(ret, AIRY_ERR_NOT_FOUND, "未注册方法返回 AIRY_ERR_NOT_FOUND");

    TEST_ASSERT_EQ(g_dispatch_called, 0, "未注册方法的handler未被调用");

    cJSON_Delete(req);
    method_dispatcher_destroy(disp);
}

void test_md_multiple_methods(void)
{
    printf("\n--- [MD] 多方法独立注册 ---\n");

    g_md_call_a = 0;
    g_md_call_b = 0;

    method_dispatcher_t *disp = method_dispatcher_create(32);
    method_dispatcher_register(disp, "method_a", md_handler_a, NULL);
    method_dispatcher_register(disp, "method_b", md_handler_b, NULL);

    /* jsonrpc 版本字段是分发前的硬前提：缺失帧在解析阶段即被拒，
     * 到不了方法表，断言 handler 调用次数时会恒为 0。 */
    cJSON *req_a = cJSON_CreateObject();
    cJSON_AddStringToObject(req_a, "jsonrpc", "2.0");
    cJSON_AddStringToObject(req_a, "method", "method_a");
    cJSON_AddNumberToObject(req_a, "id", 1);
    cJSON_AddObjectToObject(req_a, "params");

    cJSON *req_b = cJSON_CreateObject();
    cJSON_AddStringToObject(req_b, "jsonrpc", "2.0");
    cJSON_AddStringToObject(req_b, "method", "method_b");
    cJSON_AddNumberToObject(req_b, "id", 2);
    cJSON_AddObjectToObject(req_b, "params");

    method_dispatcher_dispatch(disp, req_a, NULL, NULL);
    method_dispatcher_dispatch(disp, req_b, NULL, NULL);

    TEST_ASSERT_EQ(g_md_call_a, 1, "handler_a 恰好被调用1次");
    TEST_ASSERT_EQ(g_md_call_b, 1, "handler_b 恰好被调用1次");

    cJSON_Delete(req_a);
    cJSON_Delete(req_b);
    method_dispatcher_destroy(disp);
}

void test_md_grow_beyond_capacity(void)
{
    printf("\n--- [MD] 超出初始容量注册 ---\n");

    /* 容量是初始值而非上限：超出后必须扩容成功并仍可分发。 */
    method_dispatcher_t *disp = method_dispatcher_create(2);
    TEST_ASSERT_NOT_NULL(disp, "method_dispatcher_create(2) 成功");

    static const char *names[] = {"grow_a", "grow_b", "grow_c", "grow_d", "grow_e", "grow_f"};
    int all_ok = 1;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (method_dispatcher_register(disp, names[i], dummy_handler, NULL) != 0)
            all_ok = 0;
    }
    TEST_ASSERT(all_ok, "容量 2 下连续注册 6 个方法全部成功");

    g_dispatch_called = 0;
    cJSON *req = cJSON_CreateObject();
    /* 必须带 jsonrpc 版本字段：jsonrpc_validate_request 以 2.0 为请求
     * 合法性的硬前提，缺字段的帧在解析阶段即被拒，永远到不了方法表。 */
    cJSON_AddStringToObject(req, "jsonrpc", "2.0");
    cJSON_AddStringToObject(req, "method", "grow_f");
    cJSON_AddNumberToObject(req, "id", 7);
    cJSON_AddObjectToObject(req, "params");
    TEST_ASSERT_EQ(method_dispatcher_dispatch(disp, req, NULL, NULL), 0, "grow_f 分发返回成功");
    TEST_ASSERT_EQ(g_dispatch_called, 1, "扩容后注册的方法仍可分发");

    cJSON_Delete(req);
    method_dispatcher_destroy(disp);
}

void test_md_overwrite_registration(void)
{
    printf("\n--- [MD] 覆盖注册 ---\n");

    g_v1_calls = 0;
    g_v2_calls = 0;

    method_dispatcher_t *disp = method_dispatcher_create(16);
    TEST_ASSERT_EQ(method_dispatcher_register(disp, "dup_method", v1_handler, NULL), 0,
                   "首个注册成功");
    TEST_ASSERT(method_dispatcher_register(disp, "dup_method", v2_handler, NULL) != 0,
                "重复注册被拒（方法表不可静默覆盖）");

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "jsonrpc", "2.0");
    cJSON_AddStringToObject(req, "method", "dup_method");
    cJSON_AddNumberToObject(req, "id", 1);
    cJSON_AddObjectToObject(req, "params");

    TEST_ASSERT_EQ(method_dispatcher_dispatch(disp, req, NULL, NULL), 0, "分发返回成功");

    TEST_ASSERT_EQ(g_v1_calls, 1, "v1_handler 被调用1次（原注册仍生效）");
    TEST_ASSERT_EQ(g_v2_calls, 0, "v2_handler 未被调用（重复注册未生效）");

    cJSON_Delete(req);
    method_dispatcher_destroy(disp);
}
