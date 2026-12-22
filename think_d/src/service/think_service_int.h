// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file think_service_int.h
 * @brief think_service 域拆分共享的内部类型与声明。
 *
 * 2026-12-16 域拆分：将 GCCP 会话与事件环、配置自证与 JSON 序列化从
 * think_service.c 提取至 think_service_gccp.c / think_service_json.c，
 * 跨编译单元入口统一于此声明。此头仅限 think_d/src 内部使用。
 */

#ifndef AIRY_THINK_SERVICE_INT_H
#define AIRY_THINK_SERVICE_INT_H

#include "think_orch_internal.h"

/* C-10（0.1.21）：失败归因快照（事件环内解析出的五字段证据）。 */
typedef struct {
    uint32_t stage;
    uint32_t rounds;
    uint32_t rejections;
    char affected_node[64];
    char err_detail[192];
} think_fail_attr_t;

/* think_service_gccp.c：GCCP 会话表、反馈回调与事件环。 */
uint64_t think_now_ms(void);
void think_fb_cb(int level, const char *module, const char *event, const char *data,
                 size_t data_len, void *user_data);
char *think_probe_cb(const airy_gccp_probe_t *probe, void *user_data);
void think_ans_drop(think_gccp_session_t *s);
void think_ans_clear(think_gccp_session_t *s);
void think_ans_store(think_gccp_session_t *s, const char *incoming);
void think_gc_expire(think_service_t *svc);
think_gccp_session_t *think_sess_get(think_service_t *svc, const char *session_id);
void think_gc_purge(think_service_t *svc);
void think_ev_add(think_service_t *svc, int level, const char *event, const char *data);
int think_ev_flag(const think_service_t *svc, const char *event);
void think_fail_attr(const think_service_t *svc, think_fail_attr_t *attr);

/* think_service_json.c：配置自证、槽位热重载与结果序列化。 */
int think_attest(const think_service_t *svc, const think_service_config_t *config);
void think_mw_snap(think_service_t *svc);
void think_slot_load(think_service_t *svc);
cJSON *think_plan_json(const airy_task_plan_t *plan);
cJSON *think_ev_json(const think_service_t *svc);
void think_res_meta(cJSON *root, const think_service_t *svc);
void think_stat_sync(think_service_t *svc);

#endif /* AIRY_THINK_SERVICE_INT_H */
