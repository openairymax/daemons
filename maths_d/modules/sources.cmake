# SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
# SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0
#
# @generated DO NOT EDIT
# 由 daemon_gen.py v1.15.0 自 .manifest 生成（L3 SSoT），禁手改。
# 手写域: src/svc.c 与 modules 业务源；本文件只做真装配。

set(MATHS_D_SOURCES
    src/main.c
    src/svc.c
    src/core/maths_service.c
    src/core/maths_stats.c
    src/expr/expr_eval.c
    src/expr/maths_funcs.c
    src/backend/python_backend.c
)
