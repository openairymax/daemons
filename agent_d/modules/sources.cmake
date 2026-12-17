# SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
# SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0
#
# @generated DO NOT EDIT
# 由 daemon_gen.py v1.15.0 自 .manifest 生成（L3 SSoT），禁手改。
# 手写域: src/svc.c 与 modules 业务源；本文件只做真装配。

set(AGENT_D_SOURCES
    src/main.c
    src/svc.c
    src/rpc/agent_d_rpc.c
    src/rpc/agent_run_args.c
    src/rpc/agent_run_rpc.c
    src/rpc/agent_turn_rpc.c
    src/monitor/agent_d_monitor.c
    src/monitor/agent_trace.c
    src/run/agent_review.c
    src/run/agent_run_alt.c
    src/run/agent_run_engine.c
    src/run/agent_run_exec.c
    src/run/agent_run_exec_chain.c
    src/run/agent_run_exec_plan.c
    src/run/agent_run_exec_spec.c
    src/run/agent_run_exec_tail.c
    src/run/agent_run_ledger.c
    src/run/agent_run_loop.c
    src/run/agent_run_loop_catalog.c
    src/run/agent_run_loop_exec.c
    src/run/agent_run_loop_policy.c
    src/run/agent_run_loop_seed.c
    src/run/agent_run_loop_toolcall.c
    src/run/agent_run_mem.c
    src/run/agent_run_stream.c
    src/run/agent_run_sub.c
    src/run/agent_sub_policy.c
    src/run/agent_task_ledger.c
    src/run/agent_task_orchestrate.c
    src/run/agent_turn_ckpt.c
    src/run/agent_turn_rec.c
    src/run/agent_verify.c
)
