// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

// @owner: team-B
/**
 * @file market_fetch.h
 * @brief 安装包拉取域的窄接口：只暴露取包结果，不暴露安装上下文。
 *
 * 单独成头是为了让取包实现不依赖 market_service_internal.h——
 * 后者扇入已到 G13 上限（5），新增消费者须另开窄缝。
 */

#ifndef MARKET_FETCH_H
#define MARKET_FETCH_H

#ifdef __cplusplus
extern "C" {
#endif

/* 0=已取到并解包，1=无包源（仅登记元数据），-1=下载或解包失败。 */
int mkt_fetch_pkg(const char *repo, const char *dir, const char *id);

#ifdef __cplusplus
}
#endif

#endif /* MARKET_FETCH_H */
