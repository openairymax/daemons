/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file notify_broadcast.c
 * @brief 通知广播域：WS 帧封装、JSON 转义、按客户端协议投递与 SSE 心跳。
 */

#include "notify_service.h"

#include "airy_memory.h"
#include "daemon_platform_ext.h"

#include <stdio.h>
#include <string.h>

static int notify_d_send_ws_frame(notify_client_t *client, const char *payload, size_t payload_len)
{
    if (!client || !payload || client->fd == AIRY_INVALID_SOCKET) {
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "null parameter or invalid socket");
    }

    unsigned char frame[10];
    size_t header_len = 2;
    frame[0] = 0x81;

    if (payload_len <= 125) {
        frame[1] = (unsigned char)payload_len;
    } else if (payload_len <= 65535) {
        frame[1] = 126;
        frame[2] = (unsigned char)(payload_len >> 8);
        frame[3] = (unsigned char)(payload_len & 0xFF);
        header_len = 4;
    } else {
        frame[1] = 127;
        for (int i = 0; i < 8; i++)
            frame[2 + i] = (unsigned char)(payload_len >> (56 - 8 * i));
        header_len = 10;
    }

    if (airy_sock_send(client->fd, (const char *)frame, header_len) <= 0) {
        AIRY_ERROR(AIRY_ERR_UNKNOWN, "failed to send WS frame header");
        return -1;
    }
    if (airy_sock_send(client->fd, payload, payload_len) <= 0) {
        AIRY_ERROR(AIRY_ERR_UNKNOWN, "failed to send WS frame payload");
        return -1;
    }

    return 0;
}

/* 订阅判定：无 topic 限制、客户端无 topic、broadcast、同名或订阅表命中。 */
static int ntf_subscribed(notify_d_service_t *svc, const notify_client_t *client,
                          const notify_event_t *event)
{
    int subscribed = !event->topic || !client->topic ||
                     strcmp(event->topic, "broadcast") == 0 ||
                     strcmp(client->topic, event->topic) == 0;

    if (!subscribed && event->topic && client->client_id)
        subscribed = notify_d_has_subscription(svc, event->topic, client->client_id);
    return subscribed;
}

/* JSON 转义后的字节数（不含首尾引号），单字节最长膨胀到 6 字节。 */
static size_t ntf_esc_len(const char *s)
{
    size_t n = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\' || c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t')
            n += 2;
        else if (c < 0x20)
            n += 6;
        else
            n += 1;
    }
    return n;
}

/* 把 s 转义写入 dst（不写引号），返回写入字节数；前缀需按最长 6 倍预留。 */
static size_t ntf_esc_put(char *dst, const char *s)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '"': dst[n++] = '\\'; dst[n++] = '"'; break;
        case '\\': dst[n++] = '\\'; dst[n++] = '\\'; break;
        case '\b': dst[n++] = '\\'; dst[n++] = 'b'; break;
        case '\f': dst[n++] = '\\'; dst[n++] = 'f'; break;
        case '\n': dst[n++] = '\\'; dst[n++] = 'n'; break;
        case '\r': dst[n++] = '\\'; dst[n++] = 'r'; break;
        case '\t': dst[n++] = '\\'; dst[n++] = 't'; break;
        default:
            if (c < 0x20) {
                dst[n++] = '\\';
                dst[n++] = 'u';
                dst[n++] = '0';
                dst[n++] = '0';
                dst[n++] = hex[c >> 4];
                dst[n++] = hex[c & 0x0F];
            } else {
                dst[n++] = (char)c;
            }
        }
    }
    return n;
}

/* 按客户端类型投递一帧；返回 1 表示已发送并计入 messages_sent。 */
static int ntf_deliver(notify_client_t *client, const char *json_msg, size_t msg_len,
                       const char *event_type)
{
    if (client->type == NOTIFY_CLIENT_WEBSOCKET && client->handshake_done) {
        if (notify_d_send_ws_frame(client, json_msg, msg_len) != 0)
            return 0;
    } else if (client->type == NOTIFY_CLIENT_SOCKET) {
        if (airy_sock_send(client->fd, json_msg, msg_len) <= 0)
            return 0;
    } else if (client->type == NOTIFY_CLIENT_SSE) {
        const char *ev = event_type ? event_type : "message";
        size_t need = strlen(ev) + msg_len + 24;
        char *sse = (char *)AIRY_MALLOC(need);
        if (!sse)
            return 0;
        int n = snprintf(sse, need, "event: %s\ndata: %s\n\n", ev, json_msg);
        if (n <= 0 || (size_t)n >= need) {
            AIRY_FREE(sse);
            return 0;
        }
        if (airy_sock_send(client->fd, sse, (size_t)n) <= 0) {
            AIRY_FREE(sse);
            return 0;
        }
        AIRY_FREE(sse);
    } else {
        return 0;
    }
    client->messages_sent++;
    return 1;
}

int notify_d_broadcast_event(notify_d_service_t *svc, const notify_event_t *event)
{
    if (!svc || !event) {
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    const char *ev = event->event_type ? event->event_type : "message";
    const char *topic = event->topic ? event->topic : "default";
    const char *text = event->message ? event->message : "";

    /* 正文长度由事件决定，固定 8 KiB 栈缓冲在超长消息上会被截断或越界读；
     * 按转义后长度精确分配，三条字段统一转义，避免引号破坏报文。 */
    size_t cap = 96 + ntf_esc_len(ev) + ntf_esc_len(topic) + ntf_esc_len(text);
    char *json_msg = (char *)AIRY_MALLOC(cap);
    if (!json_msg)
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "notify payload allocation failed");

    size_t off = 0;
    off += (size_t)snprintf(json_msg + off, cap - off, "{\"event\":\"");
    off += ntf_esc_put(json_msg + off, ev);
    off += (size_t)snprintf(json_msg + off, cap - off, "\",\"topic\":\"");
    off += ntf_esc_put(json_msg + off, topic);
    off += (size_t)snprintf(json_msg + off, cap - off, "\",\"message\":\"");
    off += ntf_esc_put(json_msg + off, text);
    snprintf(json_msg + off, cap - off, "\",\"timestamp\":%llu}",
             (unsigned long long)event->timestamp);

    size_t msg_len = strlen(json_msg);
    size_t broadcast_count = 0;

    for (size_t i = 0; i < NOTIFY_D_MAX_CLIENTS; i++) {
        notify_client_t *client = &svc->clients[i];
        if (!client->active)
            continue;
        if (!ntf_subscribed(svc, client, event))
            continue;
        broadcast_count += (size_t)ntf_deliver(client, json_msg, msg_len, ev);
    }

    AIRY_FREE(json_msg);
    return (int)broadcast_count;
}

void notify_d_sse_heartbeat(notify_d_service_t *svc)
{
    if (!svc)
        return;

    /* SSE 注释帧（":" 开头）按规范被客户端解析器忽略，仅维持空闲计数
     * 复位（gateway epoch watch 侧 recv 到数据即清 idle）；调用方持锁，
     * 9 字节短帧发送与 accept 路径持锁发 SSE 握手头同为既有模式。 */
    for (size_t i = 0; i < NOTIFY_D_MAX_CLIENTS; i++) {
        notify_client_t *client = &svc->clients[i];
        if (!client->active || client->type != NOTIFY_CLIENT_SSE ||
            !client->handshake_done)
            continue;
        if (airy_sock_send(client->fd, ": ping\n\n", 8) > 0)
            client->messages_sent++;
    }
}
