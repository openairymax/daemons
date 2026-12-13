/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file service_cache.h
 * @brief llm_d rpc 域·两级响应缓存的键构造与读写面。
 *
 * 自 service_request.c 按关注点切分：规范化文本、作用域指纹与 L0/L1 读写
 * 只在请求编排处被消费，单独成件后编排件只表达"先查后写"的顺序，不必同时
 * 承载键格式的全部约束。
 *
 * 键与作用域必须同源：L0（进程内 LRU）与 L1（mem_d 语义缓存）若各算一套
 * 指纹，换采样参数后仍会命中旧答案，因此格式化只在本件发生一次。
 */

#ifndef AIRY_RT_LLM_RPC_SERVICE_CACHE_H
#define AIRY_RT_LLM_RPC_SERVICE_CACHE_H

#include "cache_common.h"
#include "llm_service_types.h"

#include <stddef.h>

/* 作用域指纹容量：两个千分位整数（可带负号）远小于 32 字节。 */
#define SVC_CACHE_HINT_MAX 32

/**
 * @brief 构造规范化文本 "role:content:reasoning|"。
 *
 * 同时作为本地 LRU 键与 mem_d 语义缓存 L0 键的输入，保证两级缓存对同一
 * 请求判定一致。
 *
 * @return 文本串（调用方 AIRY_FREE），失败返回 NULL
 */
char *svc_cache_text(const llm_request_config_t *manager);

/**
 * @brief 构造缓存键 "<model>|<scope>|<text>"（调用方 AIRY_FREE）。
 *
 * 模型段必须由调用方传入实际服务该请求的模型，而非请求模型：链式切换后
 * 同一逻辑请求可能落在他处，两者答案不可互相冒充（0.1.19 §3.8.4 H8）。
 */
char *svc_cache_key(const char *model, const char *ns, const char *text);

/**
 * @brief 请求级采样参数指纹写入 buf（容量 SVC_CACHE_HINT_MAX）。
 *
 * 未声明的项记 -1000（千分位），与显式 0 区分；按千分位整数格式化，
 * 不依赖 LC_NUMERIC 小数点，且长度有界。
 */
void svc_cache_hint(const llm_request_config_t *manager, char *buf, size_t size);

/**
 * @brief 两级查询：L0 进程内 LRU → L1 mem_d 语义缓存，L1 命中回填 L0。
 *
 * B5-3 fail-closed：未显式声明 cacheable 时两级均旁路，与 svc_cache_put
 * 写入门禁同源同判。
 *
 * @param cache 本地 LRU 句柄（调用方取 svc->cache；只为句柄付费，不摘入
 *              服务实例定义）
 * @return 1 命中（*out_response 已填充）；0 未命中
 */
int svc_cache_get(cache_t *cache, const char *key, const char *text, const char *model,
                  const char *ns_hint, int cacheable, llm_response_t **out_response);

/**
 * @brief 两级写入：L0 LRU + L1 mem_d。
 *
 * B5-3 fail-closed：未显式声明 cacheable 时不写；敏感面另由 mem_d 的
 * mem_cache_admit() 拒绝。
 */
void svc_cache_put(cache_t *cache, const char *key, const char *text, const char *model,
                   const char *ns_hint, llm_response_t *resp, int cacheable);

#endif /* AIRY_RT_LLM_RPC_SERVICE_CACHE_H */
