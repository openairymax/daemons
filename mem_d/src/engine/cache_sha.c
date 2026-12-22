/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cache_sha.c
 * @brief 语义缓存精确键用 SHA-256 摘要。
 *
 * 0.1.21 门禁收敛：原自包含 SHA-256 副本删除，改调 commons airy_sha256
 * 机制件（与 agent_d 续跑令牌、airy_cli status 共用同一份实现）。
 */

#include "cache_int.h"

#include "airy_sha256.h"

#include <string.h>

void cache_sha_hex(const char *input, char out_hex[SHA256_HEX + 1])
{
    unsigned char digest[32];

    airy_sha256((const unsigned char *)input, strlen(input), digest);
    airy_hex_encode(digest, 32, out_hex);
}