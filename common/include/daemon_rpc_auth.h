/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file daemon_rpc_auth.h
 * @brief daemon RPC 调用端点凭据：gateway 转发签发、daemon 侧校验（B4-12）。
 *
 * 令牌形如 `gw<hex_wall_ms><22B mac>`，MAC 用本机安装密钥（环境变量
 * AIRY_SVC_AUTH_KEY 优先，否则数据目录内 0600 秘密文件）。只有经 gateway
 * 转发的调用才携带有效令牌，daemon 据此区分 gateway 与本机其它进程自报。
 */

#ifndef AIRY_RT_DAEMON_RPC_AUTH_H
#define AIRY_RT_DAEMON_RPC_AUTH_H

#ifdef __cplusplus
extern "C" {
#endif

/* 生成一枚 gateway 转发凭据（AIRY_MALLOC，调用方 AIRY_FREE），失败返回 NULL。 */
char *rpc_gw_make(void);

/* 校验凭据：签名有效、时间戳未超窗返回 1，否则 0。 */
int rpc_gw_ok(const char *tok);

/* 生成带能力位的 gateway 凭据（B5-06）：payload 为 `gw<hex_wall_ms>|<cap>`，
 * cap 只允许可打印非空白字符且不含分隔符 '|'，最长 48 字节。 */
char *rpc_gw_make_cap(const char *cap);

/* 校验能力凭据：签名有效、时间戳未超窗且能力位与 cap 完全一致返回 1。 */
int rpc_gw_cap_ok(const char *tok, const char *cap);

/* 校验凭据的签发与时效（不限定能力位）：合法且未超窗返回 1，否则 0。 */
int rpc_gw_tok_ok(const char *tok);

/* 签发携带调用主体与能力位的凭据：who 不可为空且不含分隔/空白，cap 同能力位约束。 */
char *rpc_gw_make_who(const char *who, const char *cap);

/* 从有效凭据提取签发主体（指向 tok 内部，无主体或凭据非法返回 NULL）。 */
const char *rpc_gw_who(const char *tok);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_RPC_AUTH_H */
