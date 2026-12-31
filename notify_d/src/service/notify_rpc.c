/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file notify_rpc.c
 * @brief 通知 JSON-RPC 方法分派域：publish、订阅维护、列表、健康与统计。
 */

#include "notify_service.h"

#include "airy_memory.h"
#include "daemon_platform_ext.h"
#include "jsonrpc_helpers.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    notify_d_service_t *svc;
    cJSON *req;
    int rid;
    char *err;
    cJSON *result;
} ntf_call_t;

typedef void (*ntf_fn_t)(ntf_call_t *c);

typedef struct {
    const char *name;
    ntf_fn_t fn;
    int status;
} ntf_method_t;

typedef struct {
    char *names[NOTIFY_D_MAX_SUBSCRIPTIONS + NOTIFY_D_MAX_CLIENTS];
    size_t count;
} ntf_topics_t;

static void ntf_publish(ntf_call_t *c)
{
    cJSON *params = cJSON_GetObjectItem(c->req, "params");
    const char *topic = jsonrpc_get_string_param(params, "topic", "default");
    const char *message = jsonrpc_get_string_param(params, "message", NULL);
    if (!message || !message[0])
        message = jsonrpc_get_string_param(params, "payload", NULL);
    const char *event_type = jsonrpc_get_string_param(params, "event", "message");

    if (!message || !message[0]) {
        c->err = jsonrpc_build_error(JSONRPC_INVALID_PARAMS, "message (or payload) is required",
                                     c->rid);
        return;
    }

    airy_mtx_lock(&c->svc->lock);
    int rc = notify_d_enqueue(c->svc, message, topic, event_type);
    size_t pending = c->svc->pending_count;
    airy_mtx_unlock(&c->svc->lock);
    if (rc != AIRY_SUCCESS) {
        c->err = jsonrpc_build_error(JSONRPC_INTERNAL_ERROR,
                                     rc == AIRY_ERR_OUT_OF_MEMORY ? "out of memory"
                                                                  : "pending queue full",
                                     c->rid);
        return;
    }

    c->result = cJSON_CreateObject();
    cJSON_AddBoolToObject(c->result, "queued", 1);
    cJSON_AddStringToObject(c->result, "topic", topic);
    cJSON_AddStringToObject(c->result, "event", event_type);
    cJSON_AddNumberToObject(c->result, "pending", (double)pending);
    cJSON_AddNumberToObject(c->result, "subscribers",
                            (double)notify_d_subscription_count(c->svc, topic));
}

static void ntf_member(ntf_call_t *c)
{
    cJSON *params = cJSON_GetObjectItem(c->req, "params");
    const char *topic = jsonrpc_get_string_param(params, "topic", NULL);
    const char *client_id = jsonrpc_get_string_param(params, "client_id", NULL);
    const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(c->req, "method"));
    int on = method && strcmp(method, "subscribe") == 0;

    if (!topic || !topic[0] || !client_id || !client_id[0]) {
        c->err = jsonrpc_build_error(JSONRPC_INVALID_PARAMS, "topic and client_id are required",
                                     c->rid);
        return;
    }

    int rc = on ? notify_d_subscribe(c->svc, topic, client_id)
                : notify_d_unsubscribe(c->svc, topic, client_id);
    if (rc != AIRY_SUCCESS) {
        c->err = jsonrpc_build_error(JSONRPC_INTERNAL_ERROR,
                                     on ? "failed to subscribe" : "failed to unsubscribe", c->rid);
        return;
    }

    c->result = cJSON_CreateObject();
    cJSON_AddStringToObject(c->result, "status", on ? "subscribed" : "unsubscribed");
    cJSON_AddStringToObject(c->result, "topic", topic);
    cJSON_AddStringToObject(c->result, "client_id", client_id);
    cJSON_AddNumberToObject(c->result, "subscribers",
                            (double)notify_d_subscription_count(c->svc, topic));
}

static void ntf_take(ntf_topics_t *t, const char *topic)
{
    if (!topic || !topic[0])
        return;
    for (size_t i = 0; i < t->count; i++) {
        if (strcmp(t->names[i], topic) == 0)
            return;
    }
    if (t->count < sizeof(t->names) / sizeof(t->names[0])) {
        char *copy = AIRY_STRDUP(topic);
        if (copy)
            t->names[t->count++] = copy;
    }
}

static void ntf_topics_free(ntf_topics_t *t)
{
    for (size_t i = 0; i < t->count; i++) {
        AIRY_FREE(t->names[i]);
        t->names[i] = NULL;
    }
    t->count = 0;
}

static void ntf_list(ntf_call_t *c)
{
    ntf_topics_t topics;
    size_t clients = 0;
    size_t subs = 0;

    topics.count = 0;
    airy_mtx_lock(&c->svc->lock);
    for (size_t i = 0; i < NOTIFY_D_MAX_CLIENTS; i++) {
        if (!c->svc->clients[i].active)
            continue;
        clients++;
        ntf_take(&topics, c->svc->clients[i].topic);
    }
    for (size_t i = 0; i < c->svc->subscription_count; i++) {
        if (!c->svc->subscriptions[i].active)
            continue;
        subs++;
        ntf_take(&topics, c->svc->subscriptions[i].topic);
    }
    airy_mtx_unlock(&c->svc->lock);

    c->result = cJSON_CreateObject();
    cJSON_AddNumberToObject(c->result, "clients", (double)clients);
    cJSON_AddNumberToObject(c->result, "subscriptions", (double)subs);

    cJSON *arr = cJSON_CreateArray();
    for (size_t k = 0; k < topics.count; k++) {
        size_t active = 0;
        airy_mtx_lock(&c->svc->lock);
        for (size_t i = 0; i < NOTIFY_D_MAX_CLIENTS; i++) {
            if (c->svc->clients[i].active && c->svc->clients[i].topic &&
                strcmp(c->svc->clients[i].topic, topics.names[k]) == 0)
                active++;
        }
        airy_mtx_unlock(&c->svc->lock);

        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "topic", topics.names[k]);
        cJSON_AddNumberToObject(item, "subscribers",
                                (double)notify_d_subscription_count(c->svc, topics.names[k]));
        cJSON_AddNumberToObject(item, "active_clients", (double)active);
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(c->result, "topics", arr);
    ntf_topics_free(&topics);
}

static void ntf_health(ntf_call_t *c)
{
    notify_d_service_t *svc = c->svc;
    size_t act = 0;
    size_t subs = 0;

    airy_mtx_lock(&svc->lock);
    size_t pending = svc->pending_count;
    int running = svc->event_running ? 1 : 0;
    uint64_t notified = svc->notified_count;
    uint64_t errors = svc->error_count;
    act = ntf_active(svc);
    for (size_t i = 0; i < svc->subscription_count; i++)
        subs += svc->subscriptions[i].active ? 1 : 0;
    airy_mtx_unlock(&svc->lock);

    uint64_t uptime = (uint64_t)time(NULL) - svc->start_time;
    double occupancy = (double)pending / (double)NOTIFY_D_MAX_PENDING;
    const char *status = (!running || pending >= NOTIFY_D_MAX_PENDING) ? "degraded" : "ok";

    c->result = cJSON_CreateObject();
    cJSON_AddStringToObject(c->result, "status", status);
    cJSON_AddStringToObject(c->result, "service", "notify_d");
    cJSON_AddNumberToObject(c->result, "queue_pending", (double)pending);
    cJSON_AddNumberToObject(c->result, "queue_capacity", (double)NOTIFY_D_MAX_PENDING);
    cJSON_AddNumberToObject(c->result, "queue_occupancy", occupancy);
    cJSON_AddBoolToObject(c->result, "consumer_running", running);
    cJSON_AddNumberToObject(c->result, "active_clients", (double)act);
    cJSON_AddNumberToObject(c->result, "subscriptions", (double)subs);
    cJSON_AddNumberToObject(c->result, "notified", (double)notified);
    cJSON_AddNumberToObject(c->result, "errors", (double)errors);
    cJSON_AddNumberToObject(c->result, "uptime_s", (double)uptime);
}

static void ntf_shutdown(ntf_call_t *c)
{
    c->result = cJSON_CreateObject();
    cJSON_AddStringToObject(c->result, "status", "shutting_down");
}

static void ntf_stats(ntf_call_t *c)
{
    notify_d_service_t *svc = c->svc;

    airy_mtx_lock(&svc->lock);
    size_t pending = svc->pending_count;
    size_t clients = ntf_active(svc);
    uint64_t notified = svc->notified_count;
    uint64_t errors = svc->error_count;
    airy_mtx_unlock(&svc->lock);

    uint64_t uptime = (uint64_t)time(NULL) - svc->start_time;
    c->result = cJSON_CreateObject();
    cJSON_AddStringToObject(c->result, "daemon", "notify_d");
    cJSON_AddNumberToObject(c->result, "uptime_s", (double)uptime);
    cJSON_AddNumberToObject(c->result, "notified", (double)notified);
    cJSON_AddNumberToObject(c->result, "errors", (double)errors);
    cJSON_AddNumberToObject(c->result, "clients", (double)clients);
    cJSON_AddNumberToObject(c->result, "pending", (double)pending);
}

static void ntf_ping(ntf_call_t *c)
{
    c->result = cJSON_CreateObject();
    cJSON_AddStringToObject(c->result, "status", "ok");
    cJSON_AddStringToObject(c->result, "service", "notify_d");
    cJSON_AddNumberToObject(c->result, "uptime_s",
                            (double)((uint64_t)time(NULL) - c->svc->start_time));
    cJSON_AddNumberToObject(c->result, "timestamp", (double)time(NULL) * 1000.0);
}

static const ntf_method_t ntf_methods[] = {
    {"publish", ntf_publish, NOTIFY_D_METHOD_HANDLED},
    {"subscribe", ntf_member, NOTIFY_D_METHOD_HANDLED},
    {"unsubscribe", ntf_member, NOTIFY_D_METHOD_HANDLED},
    {"list", ntf_list, NOTIFY_D_METHOD_HANDLED},
    {"health", ntf_health, NOTIFY_D_METHOD_HANDLED},
    {"shutdown", ntf_shutdown, NOTIFY_D_METHOD_SHUTDOWN},
    {"get_stats", ntf_stats, NOTIFY_D_METHOD_HANDLED},
    {"health_check", ntf_ping, NOTIFY_D_METHOD_HANDLED},
};

static const ntf_method_t *ntf_lookup(const char *name)
{
    for (size_t i = 0; i < sizeof(ntf_methods) / sizeof(ntf_methods[0]); i++)
        if (strcmp(ntf_methods[i].name, name) == 0)
            return &ntf_methods[i];
    return NULL;
}

int notify_d_dispatch_jsonrpc(notify_d_service_t *svc, const char *request, char *response,
                              size_t response_size)
{
    if (!svc || !request || !response || response_size == 0)
        return NOTIFY_D_METHOD_NOT_RPC;

    cJSON *req = cJSON_Parse(request);
    if (!req)
        return NOTIFY_D_METHOD_NOT_RPC;

    cJSON *m = cJSON_GetObjectItem(req, "method");
    cJSON *idj = cJSON_GetObjectItem(req, "id");
    if (!cJSON_IsString(m) || !idj) {
        cJSON_Delete(req);
        return NOTIFY_D_METHOD_NOT_RPC;
    }

    const ntf_method_t *hit = ntf_lookup(m->valuestring);
    if (!hit) {
        cJSON_Delete(req);
        return NOTIFY_D_METHOD_NOT_RPC;
    }

    ntf_call_t call = {.svc = svc,
                       .req = req,
                       .rid = cJSON_IsNumber(idj) ? idj->valueint : 0};
    hit->fn(&call);

    /* jsonrpc_build_success 在全部路径上接管 result 所有权，此处不得再释放。 */
    if (!call.err && call.result) {
        call.err = jsonrpc_build_success(call.result, call.rid);
        if (!call.err)
            call.err = jsonrpc_build_error(JSONRPC_INTERNAL_ERROR, "internal error", call.rid);
    }
    if (call.err) {
        snprintf(response, response_size, "%s", call.err);
        AIRY_FREE(call.err);
    }

    cJSON_Delete(req);
    return hit->status;
}
