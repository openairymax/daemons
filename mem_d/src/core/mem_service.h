/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file mem_service.h
 * @brief Public Memory service interface (mem.* namespace).
 *
 * Carries the runtime memory-management logic of the former syscall_router.c
 * (airy_sys_memory_write/search/get/delete), exposed as the service core of
 * the mem_d daemon.
 *
 */

#ifndef AIRY_RT_MEM_SERVICE_H
#define AIRY_RT_MEM_SERVICE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mem_service mem_service_t;

/** @brief Memory-write parameters. */
typedef struct {
    const void *data;
    size_t len;
    const char *metadata;
} mem_write_request_t;

/** @brief Memory-search result item. */
typedef struct {
    char *record_id;
    float score;
} mem_search_hit_t;

/** @brief Record-read result. */
typedef struct {
    void *data;
    size_t len;
    char *metadata;
} mem_record_t;

/** @brief Recent-record list item（记忆链展示：含内容与时间戳）。 */
typedef struct {
    char *record_id;
    void *data;
    size_t len;
    char *metadata;
    uint64_t created_at;
} mem_recent_item_t;

/**
 * @brief 读路径范围谓词（最近列表与检索共用）。
 *
 * 字段为 NULL 表示该维不限；conv/tenant 比对 metadata 中的同名键，
 * tenant 缺键时归属 default（与 hall_store 的单租户兜底一致）。
 */
typedef struct {
    const char *kb_id;
    const char *conv;
    const char *tenant;
} mem_scope_t;

mem_service_t *mem_service_create(size_t max_records);
void mem_service_destroy(mem_service_t *svc);


/**
 * @brief Write a memory record.
 * @return AIRY_SUCCESS on success; *out_record_id holds the new record ID
 *         (caller AIRY_FREEs)
 */
int mem_service_write(mem_service_t *svc, const mem_write_request_t *req, char **out_record_id);

/**
 * @brief Search memory records (descending relevance).
 * @return AIRY_SUCCESS on success; *out_hits holds the hit array,
 *         *out_count the hit count
 */
int mem_service_search(mem_service_t *svc, const char *query, uint32_t limit,
                       mem_search_hit_t **out_hits, size_t *out_count);

/**
 * @brief Search with optional scope filters.
 *
 * `kb_id` restricts to records of that knowledge base; `conv` restricts to
 * records whose metadata.conv equals it (conversation isolation). Both are
 * optional (NULL = no restriction). Filtering happens before ranking so the
 * limit is never consumed by out-of-scope records.
 */
int mem_search_scoped(mem_service_t *svc, const char *kb_id, const char *conv,
                      const char *query, uint32_t limit,
                      mem_search_hit_t **out_hits, size_t *out_count);

/** @brief 带完整范围谓词的检索（scoped 入口的扩展：含 tenant）。 */
int mem_search_scope(mem_service_t *svc, const mem_scope_t *scope, const char *query,
                     uint32_t limit, mem_search_hit_t **out_hits, size_t *out_count,
                     int *out_degraded);

/**
 * @brief Read a memory record.
 * @return AIRY_SUCCESS on success; *out_record holds the record content
 *         (caller frees via mem_record_free)
 */
int mem_service_get(mem_service_t *svc, const char *record_id, mem_record_t *out_record);

/** @brief Delete a memory record. */
int mem_service_delete(mem_service_t *svc, const char *record_id);


size_t mem_service_count(mem_service_t *svc);

/** @brief Check service readiness invariants for health probes. */
int mem_service_ready(mem_service_t *svc);
void mem_search_hits_free(mem_search_hit_t *hits, size_t count);
void mem_record_free(mem_record_t *rec);

/**
 * @brief 列出最近写入的 N 条记忆记录（记忆链展示）。
 *
 * 按写入顺序取数组尾部（最新）limit 条，倒序返回（新 → 旧），每条
 * 含完整内容与 created_at。limit 为 0 时取默认 10 条。
 * @param svc         Memory service
 * @param limit       最大条数（0 → 10）
 * @param out_items   Malloc'd 数组（按新→旧；用 mem_recent_items_free 释放）
 * @param out_count   返回条数
 * @return AIRY_SUCCESS on success
 */
int mem_service_recent(mem_service_t *svc, uint32_t limit,
                       mem_recent_item_t **out_items, size_t *out_count);

/**
 * @brief 最近记录（可按会话过滤）。
 *
 * `conv` 非空时只返回 metadata.conv 匹配的记录，全量倒序扫描后截断——
 * 不能先取最新 limit 条再过滤，否则旧会话会把窗口占满导致本会话为空。
 */
int mem_recent_scoped(mem_service_t *svc, uint32_t limit, const char *conv,
                      mem_recent_item_t **out_items, size_t *out_count);

/**
 * @brief 带完整范围谓词的最近列表。
 *
 * kb_id / conv / tenant 非空时逐条比对归属（tenant 缺键归属 default）。
 * 全量倒序扫描到凑满 limit 条为止：范围外记录不占窗口，避免旧会话或
 * 其他租户把窗口占满而使本范围为空。
 */
int mem_recent_scope(mem_service_t *svc, uint32_t limit, const mem_scope_t *scope,
                     mem_recent_item_t **out_items, size_t *out_count);

/**
 * @brief 最近列表的分页读取（0.1.21 X8-01a：水合分页 cursor）。
 *
 * 冷启动一次取 1000 条会让应答超过 RPC 缓冲（M-01/M-02），故水合改为
 * 每页 ≤50 条。`before` 是上一页返回的 `next`，语义为「写入序号的排他
 * 上界」：本次只返回写入序号 `seq < before` 的记录；传 -1 从最新开始。
 * 返回的 `*out_next` 可直接作为下一页的 before，0 表示已到最早一条；
 * `*out_has_more` 与之一致。写入序号单调递增且删除不复用，故页间删除
 * 只会让空出的序号消失，既不重复也不漏段；不依赖 created_at（秒级
 * 精度会并列）。
 */
int mem_recent_page(mem_service_t *svc, uint32_t limit, const mem_scope_t *scope,
                    int64_t before, mem_recent_item_t **out_items, size_t *out_count,
                    int64_t *out_next, int *out_has_more);
void mem_recent_items_free(mem_recent_item_t *items, size_t count);

/**
 * @brief Ingest a document into a knowledge base (KB).
 *
 * Splits the text into fixed-size chunks (UTF-8 safe boundary) and writes
 * each chunk as a memory record tagged with the KB id (metadata
 * {"kb_id":..,"doc_id":..,"chunk":N}). Records are searchable via
 * mem_service_kb_search and managed (listed/deleted) per KB.
 *
 * @param svc       Memory service
 * @param kb_id     Knowledge-base identifier (required)
 * @param doc_id    Document identifier within the KB (required)
 * @param text      Document text
 * @param len       Text length in bytes
 * @param chunk_size Chunk size in bytes (0 → default 512)
 * @param out_count Written-chunk count (optional)
 * @return AIRY_SUCCESS on success
 */
int mem_service_kb_ingest(mem_service_t *svc, const char *kb_id, const char *doc_id,
                          const void *text, size_t len, size_t chunk_size, size_t *out_count);

/**
 * @brief Search within a knowledge base only.
 * @param svc    Memory service
 * @param kb_id  KB id to filter by
 * @param query  Search query
 * @param limit  Max hits (0 → 10)
 * @param out_hits  Hit array (free with mem_search_hits_free)
 * @param out_count Hit count
 * @return AIRY_SUCCESS on success
 */
int mem_service_kb_search(mem_service_t *svc, const char *kb_id, const char *query,
                          uint32_t limit, mem_search_hit_t **out_hits, size_t *out_count);

/**
 * @brief Delete all records belonging to a knowledge base.
 * @param svc         Memory service
 * @param kb_id       KB id to delete
 * @param out_deleted Deleted-record count (optional)
 * @return AIRY_SUCCESS on success (even when the KB is empty)
 */
int mem_service_kb_delete(mem_service_t *svc, const char *kb_id, size_t *out_deleted);

/**
 * @brief List all knowledge-base ids (deduplicated).
 * @param svc       Memory service
 * @param out_kb_ids Malloc'd string array (free with mem_kb_list_free)
 * @param out_count  KB count
 * @return AIRY_SUCCESS on success
 */
int mem_service_kb_list(mem_service_t *svc, char ***out_kb_ids, size_t *out_count);
void mem_kb_list_free(char **kb_ids, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_MEM_SERVICE_H */
