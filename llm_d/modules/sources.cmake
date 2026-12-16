# SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
# SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0
#
# @generated DO NOT EDIT
# 由 daemon_gen.py v1.15.0 自 .manifest 生成（L3 SSoT），禁手改。
# 手写域: src/svc.c 与 modules 业务源；本文件只做真装配。

set(LLM_D_SOURCES
    src/main.c
    src/svc.c
    src/rpc/methods.c
    src/rpc/methods_err.c
    src/rpc/methods_probe.c
    src/rpc/methods_stream.c
    src/rpc/dispatch.c
)
