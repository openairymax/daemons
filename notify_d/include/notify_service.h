/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file notify_service.h
 * @brief Notification service core (notify.* namespace).
 *
 * Carries the notify_d service core: topic subscription registry, ring
 * event queue, multi-protocol (WebSocket / SSE / Unix Socket) broadcast
 * engine and JSON-RPC method dispatch. The network layer (accept loop, WS
 * handshake, client lifecycle) is orchestrated by src/main.c.
 *
 * 0.1.9 M4-S3：订阅键统一为 topic（wire 参数名、事件帧字段、HTTP 头
 * X-Topic）。"channel" 一词专指 channel_d 数据面传输通道，两域不再混用。
 *
 */

#ifndef AIRY_RT_NOTIFY_SERVICE_H
#define AIRY_RT_NOTIFY_SERVICE_H

#include "platform.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOTIFY_D_MAX_BUFFER 65536
#define NOTIFY_D_MAX_PENDING 1024
#define NOTIFY_D_MAX_CLIENTS 128
#define NOTIFY_D_MAX_SUBSCRIPTIONS 512
/* SSE 心跳间隔（秒）：须显著小于 gateway PEP epoch watch 的 60s 空闲
 * 超时（gateway_dispatch_pep_cache.c idle>=12 × 5s poll），否则 watch 每 60s
 * 必断线重连一次（v0.1.12 实机日志 203 次断线的根因）。 */
#define NOTIFY_D_SSE_PING_INTERVAL 25

typedef enum {
    NOTIFY_CLIENT_SOCKET,
    NOTIFY_CLIENT_WEBSOCKET,
    NOTIFY_CLIENT_SSE
} notify_client_type_t;

typedef struct {
    airy_sock_t fd;
    notify_client_type_t type;
    char *topic;
    char *client_id;
    uint64_t connected_at;
    uint64_t last_activity;
    uint64_t messages_sent;
    int active;
    char handshake_done;
} notify_client_t;

typedef struct {
    char *message;
    char *topic;
    char *event_type;
    uint64_t timestamp;
} notify_event_t;


typedef struct {
    char *client_id;
    char *topic;
    int active;
} notify_subscription_t;

typedef struct {
    airy_sock_t server_fd;
    airy_mtx_t lock;
    airy_thread_t event_thread;
    atomic_int running;
    atomic_int event_running;
    atomic_int force_stop;
    int event_started;
    uint64_t start_time;
    uint64_t last_sse_ping;
    uint64_t notified_count;
    uint64_t error_count;
    notify_client_t clients[NOTIFY_D_MAX_CLIENTS];
    notify_event_t *pending[NOTIFY_D_MAX_PENDING];
    size_t pending_head;
    size_t pending_tail;
    size_t pending_count;
    notify_subscription_t subscriptions[NOTIFY_D_MAX_SUBSCRIPTIONS];
    size_t subscription_count;
    int tcp_port;
    char *socket_path;
} notify_d_service_t;


#define NOTIFY_D_METHOD_NOT_RPC 0
#define NOTIFY_D_METHOD_HANDLED 1
#define NOTIFY_D_METHOD_SHUTDOWN 2

int notify_d_service_init(notify_d_service_t *svc);
void notify_d_service_destroy(notify_d_service_t *svc);
size_t ntf_active(const notify_d_service_t *svc);
notify_client_t *ntf_slot_get(notify_d_service_t *svc);
void ntf_slot_put(notify_client_t *client);


int notify_d_subscribe(notify_d_service_t *svc, const char *topic, const char *client_id);
int notify_d_unsubscribe(notify_d_service_t *svc, const char *topic, const char *client_id);
int notify_d_has_subscription(notify_d_service_t *svc, const char *topic, const char *client_id);
size_t notify_d_subscription_count(notify_d_service_t *svc, const char *topic);


/* Note: notify_d_enqueue does not take the lock; the caller must hold it
 * (mutually exclusive with the consumer thread), or call it in a
 * single-threaded context (unit tests). */
int notify_d_enqueue(notify_d_service_t *svc, const char *msg, const char *topic,
                     const char *event_type);
int notify_d_broadcast_event(notify_d_service_t *svc, const notify_event_t *event);

/* Drain the pending event ring: free every queued event and reset the
 * ring indices. Same lock contract as notify_d_enqueue. */
void notify_d_drain(notify_d_service_t *svc);

/* SSE 保活心跳帧（": ping\n\n" 注释帧，gateway/TUI 等 SSE 客户端据以判定
 * 连接存活）：距上次心跳 >= NOTIFY_D_SSE_PING_INTERVAL 秒时由事件循环调用。
 * 注意：notify_d_enqueue 同约定，调用方须持有 svc->lock。 */
void notify_d_sse_heartbeat(notify_d_service_t *svc);


int notify_d_dispatch_jsonrpc(notify_d_service_t *svc, const char *request, char *response,
                              size_t response_size);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_NOTIFY_SERVICE_H */
