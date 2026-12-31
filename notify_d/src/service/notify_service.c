/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file notify_service.c
 * @brief 通知服务核心域：生命周期、订阅注册表、事件环形队列与析构。
 */

#include "notify_service.h"

#include "airy_memory.h"
#include "daemon_platform_ext.h"

#include <string.h>
#include <time.h>

int notify_d_enqueue(notify_d_service_t *svc, const char *msg, const char *topic,
                     const char *event_type)
{
    if (!svc || !msg) {
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "null parameter");
    }
    if (svc->pending_count >= NOTIFY_D_MAX_PENDING) {
        AIRY_ERROR(AIRY_ERR_UNKNOWN, "pending queue full");
    }

    notify_event_t *event = (notify_event_t *)AIRY_CALLOC(1, sizeof(notify_event_t));
    if (!event) {
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "calloc failed for notify_event_t");
    }

    event->message = AIRY_STRDUP(msg);
    event->topic = topic ? AIRY_STRDUP(topic) : AIRY_STRDUP("default");
    event->event_type = event_type ? AIRY_STRDUP(event_type) : AIRY_STRDUP("message");
    event->timestamp = (uint64_t)time(NULL);

    svc->pending[svc->pending_tail] = event;
    svc->pending_tail = (svc->pending_tail + 1) % NOTIFY_D_MAX_PENDING;
    svc->pending_count++;

    return 0;
}

int notify_d_service_init(notify_d_service_t *svc)
{
    if (!svc) {
        AIRY_ERROR(AIRY_EINVAL, "svc is NULL");
    }

    __builtin_memset(svc, 0, sizeof(*svc));
    airy_mtx_init(&svc->lock);
    svc->start_time = (uint64_t)time(NULL);
    return AIRY_SUCCESS;
}

void notify_d_drain(notify_d_service_t *svc)
{
    for (size_t i = 0; i < svc->pending_count; i++) {
        size_t idx = (svc->pending_head + i) % NOTIFY_D_MAX_PENDING;
        notify_event_t *event = svc->pending[idx];
        if (event) {
            AIRY_FREE(event->message);
            AIRY_FREE(event->topic);
            AIRY_FREE(event->event_type);
            AIRY_FREE(event);
        }
        svc->pending[idx] = NULL;
    }
    svc->pending_count = 0;
    svc->pending_head = 0;
    svc->pending_tail = 0;
}

void notify_d_service_destroy(notify_d_service_t *svc)
{
    if (!svc)
        return;

    for (size_t i = 0; i < svc->subscription_count; i++) {
        notify_subscription_t *sub = &svc->subscriptions[i];
        if (sub->active) {
            AIRY_FREE(sub->client_id);
            AIRY_FREE(sub->topic);
            sub->client_id = NULL;
            sub->topic = NULL;
            sub->active = 0;
        }
    }
    svc->subscription_count = 0;

    notify_d_drain(svc);

    for (size_t i = 0; i < NOTIFY_D_MAX_CLIENTS; i++)
        ntf_slot_put(&svc->clients[i]);

    airy_mtx_destroy(&svc->lock);
}

size_t ntf_active(const notify_d_service_t *svc)
{
    size_t n = 0;
    if (!svc)
        return 0;
    for (size_t i = 0; i < NOTIFY_D_MAX_CLIENTS; i++)
        n += svc->clients[i].active ? 1 : 0;
    return n;
}

notify_client_t *ntf_slot_get(notify_d_service_t *svc)
{
    if (!svc)
        return NULL;
    for (size_t i = 0; i < NOTIFY_D_MAX_CLIENTS; i++) {
        if (!svc->clients[i].active) {
            AIRY_MEMSET(&svc->clients[i], 0, sizeof(svc->clients[i]));
            svc->clients[i].fd = AIRY_INVALID_SOCKET;
            return &svc->clients[i];
        }
    }
    return NULL;
}

void ntf_slot_put(notify_client_t *client)
{
    if (!client)
        return;
    AIRY_FREE(client->topic);
    AIRY_FREE(client->client_id);
    AIRY_MEMSET(client, 0, sizeof(*client));
    client->fd = AIRY_INVALID_SOCKET;
}

static notify_subscription_t *notify_d_find_subscription(notify_d_service_t *svc,
                                                         const char *topic, const char *client_id)
{
    for (size_t i = 0; i < svc->subscription_count; i++) {
        notify_subscription_t *sub = &svc->subscriptions[i];
        if (!sub->active)
            continue;
        if (strcmp(sub->topic, topic) == 0 && strcmp(sub->client_id, client_id) == 0)
            return sub;
    }
    return NULL;
}

int notify_d_subscribe(notify_d_service_t *svc, const char *topic, const char *client_id)
{
    if (!svc || !topic || !client_id || !topic[0] || !client_id[0]) {
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "topic and client_id are required");
    }

    airy_mtx_lock(&svc->lock);

    if (notify_d_find_subscription(svc, topic, client_id)) {
        airy_mtx_unlock(&svc->lock);
        return AIRY_SUCCESS;
    }

    notify_subscription_t *slot = NULL;
    for (size_t i = 0; i < svc->subscription_count; i++) {
        if (!svc->subscriptions[i].active) {
            slot = &svc->subscriptions[i];
            break;
        }
    }
    if (!slot && svc->subscription_count < NOTIFY_D_MAX_SUBSCRIPTIONS)
        slot = &svc->subscriptions[svc->subscription_count];

    if (!slot) {
        airy_mtx_unlock(&svc->lock);
        AIRY_ERROR(AIRY_ERR_UNKNOWN, "subscription registry full");
    }

    slot->client_id = AIRY_STRDUP(client_id);
    slot->topic = AIRY_STRDUP(topic);
    if (!slot->client_id || !slot->topic) {
        AIRY_FREE(slot->client_id);
        AIRY_FREE(slot->topic);
        slot->client_id = NULL;
        slot->topic = NULL;
        airy_mtx_unlock(&svc->lock);
        AIRY_ERROR(AIRY_ERR_OUT_OF_MEMORY, "strdup failed for subscription");
    }
    slot->active = 1;

    size_t idx = (size_t)(slot - svc->subscriptions);
    if (idx >= svc->subscription_count)
        svc->subscription_count = idx + 1;

    airy_mtx_unlock(&svc->lock);
    return AIRY_SUCCESS;
}

int notify_d_unsubscribe(notify_d_service_t *svc, const char *topic, const char *client_id)
{
    if (!svc || !topic || !client_id || !topic[0] || !client_id[0]) {
        AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "topic and client_id are required");
    }

    airy_mtx_lock(&svc->lock);
    notify_subscription_t *sub = notify_d_find_subscription(svc, topic, client_id);
    if (sub) {
        AIRY_FREE(sub->client_id);
        AIRY_FREE(sub->topic);
        sub->client_id = NULL;
        sub->topic = NULL;
        sub->active = 0;
    }
    airy_mtx_unlock(&svc->lock);

    return AIRY_SUCCESS;
}

int notify_d_has_subscription(notify_d_service_t *svc, const char *topic, const char *client_id)
{
    if (!svc || !topic || !client_id)
        return 0;

    airy_mtx_lock(&svc->lock);
    int found = notify_d_find_subscription(svc, topic, client_id) != NULL;
    airy_mtx_unlock(&svc->lock);
    return found;
}

size_t notify_d_subscription_count(notify_d_service_t *svc, const char *topic)
{
    if (!svc || !topic)
        return 0;

    airy_mtx_lock(&svc->lock);
    size_t count = 0;
    for (size_t i = 0; i < svc->subscription_count; i++) {
        notify_subscription_t *sub = &svc->subscriptions[i];
        if (sub->active && strcmp(sub->topic, topic) == 0)
            count++;
    }
    airy_mtx_unlock(&svc->lock);
    return count;
}
