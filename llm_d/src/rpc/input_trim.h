// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file input_trim.h
 * @brief llm_d 输入侧上下文裁剪：超窗时保留 system + 最近若干轮。
 *
 * 输出截断（max_tokens）已有 note_truncation；输入侧此前没有任何预算判定，
 * 长会话只能把整段历史发给上游，超过服务端上下文窗口即 400/静默截断。
 * 本模块只做确定性的“丢最旧、保 system、保最新”裁剪，并把丢弃条数回传给
 * 调用方写进响应，处置策略（压缩/摘要/重试）仍留给上层。
 */

#ifndef LLM_D_INPUT_TRIM_H
#define LLM_D_INPUT_TRIM_H

#include <stddef.h>
#include <stdint.h>

#include "llm_service_types.h"

/** 释放被丢弃消息自有字段；调用方传入自己的析构实现。 */
typedef void (*llm_msg_release_fn)(llm_message_t *msg);

/**
 * @brief 解析本轮输入 token 预算。
 *
 * 优先级：AIRY_LLM_INPUT_BUDGET_TOKENS（运维显式值）> 请求 num_ctx >
 * provider 声明窗口；窗口未知返回 0（不做裁剪，避免凭空造上限）。
 * 已知窗口时预留输出预算与固定安全余量。
 *
 * @param cfg             请求配置（可为 NULL）
 * @param provider_window provider 声明的上下文窗口，0 = 未知
 * @return 输入预算（token），0 = 不裁剪
 */
uint32_t llm_input_budget_tokens(const llm_request_config_t *cfg, uint32_t provider_window);

/** 最近保留轮数对应的消息条数（轮 = user + assistant 两条）。 */
size_t llm_input_keep_messages(void);

/**
 * @brief 原地裁剪消息数组：保留前缀 system 与最新尾部，丢弃最旧部分。
 *
 * 裁剪点会向后对齐到完整轮次（不把 tool 结果与其 tool_calls 拆开），
 * 并且至少保留 min_keep_messages 条尾部消息（除非总数本就不足）。
 * 被丢弃项先经 release 释放再清零，末尾空槽保证上层析构不会重复释放。
 *
 * @param msgs               消息数组（原地修改）
 * @param count              原消息条数
 * @param budget_tokens      输入预算，0 = 不裁剪
 * @param min_keep_messages  尾部最少保留条数，0 按 1 处理
 * @param release            丢弃项析构器，可为 NULL（仅移位）
 * @return 丢弃的条数（0 = 未裁剪）
 */
size_t llm_trim_messages(llm_message_t *msgs, size_t count, uint32_t budget_tokens,
                         size_t min_keep_messages, llm_msg_release_fn release);

#endif /* LLM_D_INPUT_TRIM_H */
