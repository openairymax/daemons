// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file streambuf.c
 * @brief Provider 域字节累积与控制帧发射（SSoT，B16-S3）。
 *
 * 两件事与 SSE 分帧无关，故独立于 core/sse.c：
 * - 缓冲增长：按需倍增并保持 NUL 结尾，供分帧缓冲、原始响应体留存与
 *   适配层文本累积共用（toolstream.c、adapters/messages.c 直接调用）。
 * - 控制帧发射：帧格式权威在 commons/include/airy_llm_stream.h，本件只
 *   负责分段回调与取消传播，两条流式路径（行协议/具名事件）与工具续接
 *   循环共用同一套帧边界。
 *
 * 帧各段须 NUL 结尾：llm_stream_callback 对 chunk 调 strlen()，非结尾数组
 * 会栈越界（ASan 2026-08-16 实测捕获）。三段任一返回非 0 立即停止，避免
 * 取消后继续向已断开的对端写帧。
 */

#include "airy_llm_stream.h"
#include "airy_memory.h"
#include "airy_prov/provider_stream.h"

#include <string.h>

char *prov_buf_add(char *buf, size_t *cap, size_t *len, const char *data, size_t dlen)
{
    if (!buf) {
        *cap = 0;
        *len = 0;
    }
    if (!data || dlen == 0)
        return buf;

    size_t needed = *len + dlen + 1;
    if (needed > *cap) {
        size_t new_cap = *cap > 0 ? *cap : 4096;
        while (new_cap < needed)
            new_cap *= 2;
        char *ptr = (char *)AIRY_REALLOC(buf, new_cap);
        if (!ptr)
            return NULL;
        buf = ptr;
        *cap = new_cap;
    }
    __builtin_memcpy(buf + *len, data, dlen);
    *len += dlen;
    buf[*len] = '\0';
    return buf;
}

char *provider_buf_append(char *buf, size_t *cap, size_t *len, const char *text)
{
    return text ? prov_buf_add(buf, cap, len, text, strlen(text)) : buf;
}

int provider_emit_tool_frame(llm_stream_callback_t cb, void *ud, const char *tc_json)
{
    if (!cb || !tc_json)
        return 0;
    char pre[3] = {(char)AIRY_LLM_STREAM_RS, AIRY_LLM_STREAM_TAG_TOOL, '\0'};
    char post[2] = {(char)AIRY_LLM_STREAM_RS, '\0'};
    int rc = cb(pre, ud);
    if (rc)
        return rc;
    rc = cb(tc_json, ud);
    if (rc)
        return rc;
    return cb(post, ud);
}

/* Reasoning frame: RS 'R' <reasoning_content> RS。DeepSeek thinking 模式要求
 * assistant 轮的 reasoning_content 在工具续接轮回传（否则上游 400），流式
 * 路径必须透出，否则工具循环断裂。 */
int provider_emit_reasoning_frame(llm_stream_callback_t cb, void *ud, const char *reasoning)
{
    if (!cb || !reasoning || !reasoning[0])
        return 0;
    char pre[3] = {(char)AIRY_LLM_STREAM_RS, AIRY_LLM_STREAM_TAG_REASON, '\0'};
    char post[2] = {(char)AIRY_LLM_STREAM_RS, '\0'};
    int rc = cb(pre, ud);
    if (rc)
        return rc;
    rc = cb(reasoning, ud);
    if (rc)
        return rc;
    return cb(post, ud);
}
