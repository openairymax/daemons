/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cache_admit.c
 * @brief 语义缓存准入（B5 安全门禁，fail-closed：敏感面与密钥前缀一律拒入缓存）。
 */

#include "cache.h"
#include "log_sanitizer.h"

#include <ctype.h>
#include <string.h>

/* 私有路径：命中即拒（不区分大小写）。 */
static const char *const CACHE_DENY_PATHS[] = {
    "/home/", "/users/", "/root/", "c:\\users\\", "~/",
    ".ssh", ".aws", ".gnupg", ".netrc", ".kube/config",
};

/* 裸文本密钥前缀：log_sanitizer 默认模式仅覆盖属性式字段（api_key=…），
 * 不含裸串，机制侧自行叠加（区分大小写）。 */
static const char *const CACHE_DENY_PREFIXES[] = {
    "sk-", "ghp_", "gho_", "github_pat_", "xoxb-", "xoxp-", "AKIA",
    "-----BEGIN ",
};

static int cache_contains_ci(const char *haystack, const char *needle)
{
    size_t nl = strlen(needle);
    if (nl == 0 || strlen(haystack) < nl)
        return 0;
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl)
            return 1;
    }
    return 0;
}

int mem_cache_admit(const char *text)
{
    if (!text || !*text)
        return 0;

    if (log_contains_sensitive(text))
        return 0;

    for (size_t i = 0; i < sizeof(CACHE_DENY_PATHS) / sizeof(CACHE_DENY_PATHS[0]); i++) {
        if (cache_contains_ci(text, CACHE_DENY_PATHS[i]))
            return 0;
    }
    for (size_t i = 0; i < sizeof(CACHE_DENY_PREFIXES) / sizeof(CACHE_DENY_PREFIXES[0]); i++) {
        if (strstr(text, CACHE_DENY_PREFIXES[i]) != NULL)
            return 0;
    }
    return 1;
}
