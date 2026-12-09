// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_persist_len.c
 * @brief 持久化记录 len 字段钳位回归（0.1.21 §45.23 P1-13）。
 *
 * JSONL 中的 len 由文件携带、不可信：旧实现直接用它做 memcpy 长度，
 * 伪造 len 大于实际字符串时越过 valuestring 读堆外数据。本用例写入
 * 一条 len 远超内容长度的记录，断言载入后长度被钳到真实 strlen，
 * 且内容完整；ASan 腿同时覆盖越界读。
 */

#include "core/mem_service.h"

#include "airy_memory.h"
#include "platform_paths.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_home[256];
static char g_jsonl[512];

static void seed_home(void)
{
    snprintf(g_home, sizeof(g_home), "/tmp/agentrt_mem_len_%d", (int)getpid());
    snprintf(g_jsonl, sizeof(g_jsonl), "%s/data/agentrt/memory/mem.jsonl", g_home);

    setenv("AIRY_HOME", g_home, 1);
    assert(airy_paths_init() == 0);
}

static void seed_corrupt_file(void)
{
    /* airy_paths_init 只解析路径、不建目录；服务尚未创建，需自行落盘父目录。 */
    char path[512];
    (void)mkdir(g_home, 0700);
    snprintf(path, sizeof(path), "%s/data", g_home);
    (void)mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/data/agentrt", g_home);
    (void)mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/data/agentrt/memory", g_home);
    (void)mkdir(path, 0700);

    FILE *f = fopen(g_jsonl, "wb");
    if (!f)
        fprintf(stderr, "fopen(%s): %s\n", g_jsonl, strerror(errno));
    assert(f != NULL);
    /* len 声明 999999，实际内容 3 字节。 */
    fprintf(f,
            "{\"record_id\":\"bad_huge\",\"data\":\"abc\",\"metadata\":null,"
            "\"created_at\":1700000000,\"len\":999999}\n");
    /* len 类型非法：应按实际长度处理而不是当作 0 丢内容。 */
    fprintf(f,
            "{\"record_id\":\"bad_type\",\"data\":\"de\",\"metadata\":null,"
            "\"created_at\":1700000001,\"len\":\"x\"}\n");
    assert(fclose(f) == 0);
}

static void check_record(mem_service_t *svc, const char *id, const char *want)
{
    mem_record_t rec;
    memset(&rec, 0, sizeof(rec));
    assert(mem_service_get(svc, id, &rec) == AIRY_SUCCESS);
    assert(rec.len == strlen(want));
    assert(rec.data != NULL && memcmp(rec.data, want, rec.len) == 0);
    mem_record_free(&rec);
}

static void clean_home(void)
{
    char path[512];
    remove(g_jsonl);
    snprintf(path, sizeof(path), "%s/data/agentrt/memory", g_home);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/data/agentrt", g_home);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/data", g_home);
    rmdir(path);
    rmdir(g_home);
}

int main(void)
{
    seed_home();
    seed_corrupt_file();

    mem_service_t *svc = mem_service_create(8);
    assert(svc != NULL);

    check_record(svc, "bad_huge", "abc");
    check_record(svc, "bad_type", "de");
    assert(mem_service_count(svc) == 2);

    mem_service_destroy(svc);
    clean_home();
    printf("mem persist len clamp: PASSED\n");
    return 0;
}
