/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file agent_run_rc.h
 * @brief run 终态码词表（窄头）。
 *
 * 复核、编排等旁路只需要「终态是什么」这一层词汇，不需要引擎契约
 * （会话结构、事件 sink、execute 入口）。把终态码独立成窄头，使这些
 * 旁路不因消费一个常量而拉入整套引擎声明。
 */

#ifndef AIRY_RT_DAEMON_AGENT_RUN_RC_H
#define AIRY_RT_DAEMON_AGENT_RUN_RC_H

/* 工具连败熔断（终局失败，原因随 response / error 事件通道回传）。 */
#define AGENT_RUN_RC_TOOL_FUSE 2
/* 编排分支（subagent spawn/invoke）失败同为终局失败，rc 取本值；具体原因
 * （阶段 + 契约错误符号）随 response / error 事件通道回传。 */
#define AGENT_RUN_RC_SUBAGENT_FAIL 3
/* 无输出终态（L-9）：rc=0 但终局正文为空。空串不是结果——持久化它会让
 * 会话历史出现「成功但空白」的轮次；按失败回传，使上层可重试或改写提示。 */
#define AGENT_RUN_RC_EMPTY 6
/* 完成判据未满足（C-17）：产物存在但不符合判据，属确定性失败，原样重试
 * 无意义，必须按逐项证据修复产物后重新提交（next_action=adjust）。 */
#define AGENT_RUN_RC_UNMET 7
/* 判据无法取证（C-17 回退）：verifier 连续不可达，复核未能执行。既非通过
 * 也非失败，状态记为 unverified，不得显示 completed。 */
#define AGENT_RUN_RC_UNVERIFIED 8
/* LLM 上游失败（D-10）：complete_stream 传输失败或 'E' 帧携带非零错误码。
 * 独立 rc 使「服务不可达 / 鉴权失败 / 超时」可分类，明细经 fail_msg 透传。 */
#define AGENT_RUN_RC_LLM_FAIL 9

#endif /* AIRY_RT_DAEMON_AGENT_RUN_RC_H */
