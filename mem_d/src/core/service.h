/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service.h
 * @brief Memory service internal structure declarations.
 */

#ifndef MEM_SERVICE_INTERNAL_H
#define MEM_SERVICE_INTERNAL_H

#include "mem_service.h"
#include "hindex.h"

#include "engine/vector.h"
#include "engine/emb_client.h"

#include "platform.h"

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>


typedef struct {
    char *record_id;
    void *data;
    size_t len;
    char *metadata;
    float score;
    uint64_t created_at;
    /* 单调写入序号（删除不复用、不重排）：分页游标的唯一依据。
     * 不能用数组下标，删除压实会让下标前移而与已交付页重叠。 */
    uint64_t seq;
    mem_tfidf_vec_t vec;
    float *emb;
    size_t emb_dim;
} mem_record_entry_t;

struct mem_service {
    mem_record_entry_t *records;
    size_t record_count;
    size_t max_records;
    uint64_t write_seq; /* 下一个待分配的写入序号（只增不减） */
    hindex_t record_index;
    mem_df_table_t df_table;
    float tfidf_weight;
    mem_emb_client_t emb;
    airy_mtx_t lock;
    int initialized;
    char *jsonl_path;
    FILE *jsonl_append_fp;
};

/* Internal helpers used by persist / service modules */
void mem_record_build_vector(mem_service_t *svc, mem_record_entry_t *rec);

/* Internal — shared across service modules (kb.c calls these) */
int  mem_service_search_filtered(mem_service_t *svc, const char *kb_id, const char *query,
                                 uint32_t limit, mem_search_hit_t **out_hits,
                                 size_t *out_count);
int mem_search_scoped(mem_service_t *svc, const char *kb_id, const char *conv,
                      const char *query, uint32_t limit,
                      mem_search_hit_t **out_hits, size_t *out_count);
int mem_recent_scoped(mem_service_t *svc, uint32_t limit, const char *conv,
                      mem_recent_item_t **out_items, size_t *out_count);
int mem_recent_scope(mem_service_t *svc, uint32_t limit, const mem_scope_t *scope,
                     mem_recent_item_t **out_items, size_t *out_count);
int mem_search_scope(mem_service_t *svc, const mem_scope_t *scope, const char *query,
                     uint32_t limit, mem_search_hit_t **out_hits, size_t *out_count,
                     int *out_degraded);
/* metadata.conv 匹配（scope.c 实现，检索与最近列表共用） */
int mem_rec_in_conv(const mem_record_entry_t *rec, const char *conv);
/* metadata.tenant 匹配；缺键归属 default（单租户兜底） */
int mem_rec_tenant(const mem_record_entry_t *rec, const char *tenant);
/* 深拷贝记录内容与 metadata（调用方须持锁，结果由调用方释放） */
int mem_rec_copy_out(const mem_record_entry_t *rec, void **out_data, size_t *out_len,
                     char **out_meta);
void mem_remove_record_at(mem_service_t *svc, size_t idx);
/* 载入期容量准备：满则淘汰内存里最旧的一条，返回淘汰条数（0/1）。 */
size_t mem_cap_room(mem_service_t *svc);

#endif /* MEM_SERVICE_INTERNAL_H */
