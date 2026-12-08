/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file agent_run_drain.h
 * @brief 退出排水观测面（窄头）。
 *
 * 停机路径只关心「还有多少在途回合」与「全部置取消」，不需要引擎的
 * 会话结构、循环契约与流式状态。服务装配层因此只消费本头。
 */

#ifndef AIRY_RT_DAEMON_AGENT_RUN_DRAIN_H
#define AIRY_RT_DAEMON_AGENT_RUN_DRAIN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 在途回合数（D-12 退出排水观测：注册表条目在 run 结束才注销）。 */
size_t run_active_cnt(void);

/** @brief 排水兜底：全部在途会话置取消，返回受影响数。 */
int agent_run_cancel_all(void);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_AGENT_RUN_DRAIN_H */
