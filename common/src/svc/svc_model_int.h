// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file svc_model_int.h
 * @brief model.yaml 默认模型与槽位域的内部契约头。
 *
 * 2026-12-16 G24 域拆分自 svc_model_defaults.c（779 行 → 两 TU）：默认
 * 模型扫描保留在 svc_model_defaults.c，槽位读写与落盘迁入
 * svc_model_slots.c，两文件共享的 YAML 打开与布尔解析经本头声明。
 */

#ifndef SVC_MODEL_INT_H
#define SVC_MODEL_INT_H

#include "yaml_minimal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 打开并解析 yaml 文档；失败返回 NULL，调用方无需清理。 */
yaml_document_t *svc_yaml_open(const char *path);

/* 布尔字面量：true/yes/on/1 与 false/no/off/0（大小写不敏感）；未知值
 * 返回 -1，不与 false 混淆。 */
int svc_yaml_bool(const char *val);

#ifdef __cplusplus
}
#endif

#endif /* SVC_MODEL_INT_H */
