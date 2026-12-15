/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file builtin_net_parse.c
 * @brief 搜索文本解析与查询改写域：SERP HTML 抽取、中文查询兜底、provider JSON 解析
 *
 *        本单元不发起任何网络请求，只做纯文本/JSON 变换：
 *          - URL 查询参数编码、HTML 实体反转义与去标签；
 *          - SERP 结果/摘要正则抽取与截断标记；
 *          - 中文长查询分词退化检测与改写（去意图词 + 连续中文插空格）；
 *          - provider JSON 结果数组定位与条目提取。
 *        跨单元入口（builtin_url_encode / web_search_extract /
 *        web_search_results_degraded / web_search_rewrite_query /
 *        net_search_json）声明集中在 builtin_net_internal.h。
 */

#include "builtin/builtin_net_internal.h"

#include "airy_regex.h"

void builtin_url_encode(const char *in, char *out, size_t out_cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *c = (const unsigned char *)in; *c && o + 3 < out_cap; c++) {
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
            *c == '-' || *c == '_' || *c == '.' || *c == '~') {
            out[o++] = (char)*c;
        } else {
            out[o++] = '%';
            out[o++] = hex[*c >> 4];
            out[o++] = hex[*c & 0xF];
        }
    }
    out[o] = '\0';
}

static void builtin_html_unescape(char *s)
{
    char *r = s;
    while (*s) {
        if (*s == '&') {
            if (strncmp(s, "&amp;", 5) == 0) {
                *r++ = '&';
                s += 5;
                continue;
            }
            if (strncmp(s, "&lt;", 4) == 0) {
                *r++ = '<';
                s += 4;
                continue;
            }
            if (strncmp(s, "&gt;", 4) == 0) {
                *r++ = '>';
                s += 4;
                continue;
            }
            if (strncmp(s, "&quot;", 6) == 0) {
                *r++ = '"';
                s += 6;
                continue;
            }
            if (strncmp(s, "&#x27;", 6) == 0 || strncmp(s, "&#39;", 5) == 0) {
                *r++ = '\'';
                s += (strncmp(s, "&#x27;", 6) == 0) ? 6 : 5;
                continue;
            }
            if (strncmp(s, "&nbsp;", 6) == 0) {
                *r++ = ' ';
                s += 6;
                continue;
            }
        }
        *r++ = *s++;
    }
    *r = '\0';
}

/* 去标签并反转义实体。实体反转义必须作用于输出起点：旧实现把已移动到
 * 串尾的 s 传给 unescape，等于完全不反转义（标题里的 &amp; 原样输出）。 */
static void builtin_strip_html(char *s)
{
    char *start = s;
    char *r = s;
    while (*s) {
        if (*s == '<') {
            while (*s && *s != '>')
                s++;
            if (*s)
                s++;
            continue;
        }
        *r++ = *s++;
    }
    *r = '\0';
    builtin_html_unescape(start);
}

static void snip_take(const char *base, const regmatch_t *m, char *snip, size_t cap)
{
    size_t len = (size_t)(m->rm_eo - m->rm_so);
    if (len > cap - 1)
        len = cap - 1;
    AIRY_MEMCPY(snip, base + m->rm_so, len);
    snip[len] = '\0';
    builtin_strip_html(snip);
}

/* Generic search-result extraction: pull up to max entries from html using a
 * result regex + snippet regex, writing to buf (line-separated:
 * "[N] title\n    url\n    snippet\n"). */
int web_search_extract(const char *html, const char *res_pattern, const char *snip_pattern, int max,
                       char *buf, size_t buf_cap, size_t *buf_len, int *count)
{
    regex_t re, re_s;
    if (regcomp(&re, res_pattern, REG_EXTENDED) != 0) return -1;
    int has_s = (regcomp(&re_s, snip_pattern, REG_EXTENDED) == 0);

    const char *cur = html;
    regmatch_t m[3];
    while (*count < max && regexec(&re, cur, 3, m, 0) == 0) {
        size_t url_len = (size_t)(m[1].rm_eo - m[1].rm_so);
        size_t title_len = (size_t)(m[2].rm_eo - m[2].rm_so);
        char *url = (char *)AIRY_MALLOC(url_len + 1);
        char *title = (char *)AIRY_MALLOC(title_len + 1);
        if (!url || !title) {
            AIRY_FREE(url);
            AIRY_FREE(title);
            break;
        }
        AIRY_MEMCPY(url, cur + m[1].rm_so, url_len);
        url[url_len] = '\0';
        AIRY_MEMCPY(title, cur + m[2].rm_so, title_len);
        title[title_len] = '\0';
        builtin_strip_html(title);

        char snippet[512] = "";
        if (has_s) {
            const char *sp = cur + m[0].rm_eo;
            /* 摘要片段可能不在结果块起始处（Bing 的 class="b_lineclamp…"、
             * DDG 的 result__snippet 都在标题之后），先按 class= 逐处探测，
             * 全部失败再对结果块整体试一次。 */
            const char *probe = strstr(sp, "class=");
            regmatch_t sm[2];
            while (probe) {
                if (regexec(&re_s, probe, 2, sm, 0) == 0) {
                    snip_take(probe, &sm[1], snippet, sizeof(snippet));
                    break;
                }
                probe = strstr(probe + 6, "class=");
            }
            if (!probe && regexec(&re_s, sp, 2, sm, 0) == 0)
                snip_take(sp, &sm[1], snippet, sizeof(snippet));
        }

        size_t need = title_len + url_len + strlen(snippet) + 24;
        if (*buf_len + need >= buf_cap) {
            builtin_append_trunc_mark(buf, buf_cap, *buf_len, "\n[search truncated]");
            AIRY_FREE(url);
            AIRY_FREE(title);
            break;
        }
        int w = snprintf(buf + *buf_len, buf_cap - *buf_len, "[%d] %s\n    %s\n    %s\n",
                         *count + 1, title, url, snippet);
        if (w < 0 || (size_t)w >= buf_cap - *buf_len) {
            /* 截断：钳位后停止，避免 *buf_len 越过 buf_cap 使后续
             * buf_cap - *buf_len 下溢。 */
            *buf_len = buf_cap - 1;
            AIRY_FREE(url);
            AIRY_FREE(title);
            break;
        }
        *buf_len += (size_t)w;
        (*count)++;
        AIRY_FREE(url);
        AIRY_FREE(title);
        cur += m[0].rm_eo;
    }
    regfree(&re);
    if (has_s)
        regfree(&re_s);
    return 0;
}

/* ---- 中文查询兜底（2026-08-20）----
 * Bing 对「无空格长中文查询」分词退化：返回汉字字典/拼音词条而非网页
 * 结果（实测 "宇树科技 上市 时间 股票代码" 返回"宇（汉语汉字）_百度百科"
 * 等，用户会话中 agent 报"一直返回字典结果"即此现象）。行业级搜索依赖
 * 查询改写；无分词器时用两条启发式兜底：
 *   1) 移除高频查询意图词（时间/股票代码/是什么…），保留核心实体；
 *   2) 对剩余连续中文每 4 字插入空格（"宇树科技上市" → "宇树科技 上市"）。
 * 组合实测可将退化查询恢复为正常新闻结果。改写仅在检测到退化时启用，
 * 正常查询零开销。 */

/* 标题是否命中字典特征（Bing 分词退化时的典型产物）。 */
static int web_search_is_dict_hit(const char *title)
{
    static const char *const dict_markers[] = {
        "汉字", "拼音", "部首", "笔顺", "组词", "词典", "字典",
        "汉语", "意思", "释义", "笔画",
    };
    for (size_t i = 0; i < sizeof(dict_markers) / sizeof(dict_markers[0]); i++) {
        if (strstr(title, dict_markers[i])) return 1;
    }
    return 0;
}

/* 扫描提取结果（"[N] title\n    url\n    snippet\n"），条目 ≥2 且过半
 * 命中字典特征 → 判定该查询分词退化。 */
int web_search_results_degraded(const char *buf)
{
    int total = 0, dict = 0;
    const char *p = buf;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        const char *title = strchr(p, ']');
        if (title && title < nl) {
            total++;
            if (web_search_is_dict_hit(title + 1))
                dict++;
        }
        p = nl + 1;
    }
    return (total >= 2 && dict >= (total + 1) / 2) ? 1 : 0;
}

/* 对连续非 ASCII 段（中文等，≥5 字符）每 4 字符插入空格，修复 Bing
 * 对长中文串的分词退化。原地改写（s 是调用方的可写缓冲）。 */
static void web_search_space_cjk(char *s, size_t cap)
{
    char tmp[2048];
    size_t o = 0;
    size_t lim = (cap < sizeof(tmp)) ? cap : sizeof(tmp);
    size_t run = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && o + 2 < lim;) {
        if (*p < 0x80) {
            tmp[o++] = (char)*p++;
            run = 0;
            continue;
        }
        if (*p < 0xC0) { /* 续字节：与所属首字节同属一个码点，不计入 run */
            tmp[o++] = (char)*p++;
            continue;
        }
        tmp[o++] = (char)*p++;
        /* run 满 4 且后面仍是非 ASCII：说明该串至少 5 个字，插入空格 */
        if (++run % 4 == 0 && *p >= 0x80 && o + 1 < lim)
            tmp[o++] = ' ';
    }
    tmp[o] = '\0';
    if (o < cap)
        snprintf(s, cap, "%s", tmp);
}

/* 改写退化查询：移除高频意图词（触发 Bing 词典分词的词）→ 连续中文插
 * 空格。改写后与原查询相同（无可改之处）返回 0。 */
int web_search_rewrite_query(const char *in, char *out, size_t cap)
{
    static const char *const intent_words[] = {
        "股票代码", "时间", "是什么", "怎么回事", "为什么", "什么时候",
        "多久", "多少", "哪个", "哪里", "如何", "怎么", "是否", "有没有",
    };
    size_t o = 0;
    const char *p = in;
    while (*p && o + 1 < cap) {
        const char *before = p;
        for (size_t i = 0; i < sizeof(intent_words) / sizeof(intent_words[0]); i++) {
            size_t wl = strlen(intent_words[i]);
            if (strncmp(p, intent_words[i], wl) == 0) {
                p += wl;
                break;
            }
        }
        if (p == before)
            out[o++] = *p++;
    }
    out[o] = '\0';
    web_search_space_cjk(out, cap);
    return (strcmp(in, out) != 0) ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * provider JSON 响应解析
 * ------------------------------------------------------------------------- */

static const char *json_text(const cJSON *item, const char *key)
{
    const cJSON *n = cJSON_GetObjectItem(item, key);
    return (cJSON_IsString(n) && n->valuestring && n->valuestring[0]) ? n->valuestring : NULL;
}

static const char *pick_str(const cJSON *it, const char *a, const char *b, const char *c)
{
    const char *s = json_text(it, a);
    if (!s && b)
        s = json_text(it, b);
    if (!s && c)
        s = json_text(it, c);
    return s;
}

/* 在常见响应外壳里找结果数组：Bing(webPages.value)、Brave(web.results)、
 * Serper(organic_results)、Tavily(results) 以及通用 results/items/data。 */
static const cJSON *find_items(const cJSON *node, int depth)
{
    static const char *const keys[] = {"results", "items", "value",   "data", "webPages",
                                       "web",     "organic_results", "entries"};
    if (cJSON_IsArray(node))
        return node;
    if (!cJSON_IsObject(node) || depth > 2)
        return NULL;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const cJSON *n = cJSON_GetObjectItem(node, keys[i]);
        if (cJSON_IsArray(n))
            return n;
    }
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const cJSON *r = find_items(cJSON_GetObjectItem(node, keys[i]), depth + 1);
        if (r)
            return r;
    }
    return NULL;
}

int net_search_json(const char *json, int max, char *buf, size_t cap, size_t *len)
{
    if (!json || !buf || !len || max <= 0 || cap == 0)
        return 0;
    cJSON *root = cJSON_Parse(json);
    if (!root)
        return 0;

    const cJSON *items = find_items(root, 0);
    int count = 0;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, items) {
        if (count >= max)
            break;
        const char *url = pick_str(it, "url", "link", "href");
        const char *title = pick_str(it, "title", "name", "heading");
        const char *snip = pick_str(it, "snippet", "description", "content");
        if (!snip)
            snip = pick_str(it, "text", "summary", NULL);
        if (!url || !title)
            continue;
        size_t need = strlen(title) + strlen(url) + (snip ? strlen(snip) : 0) + 24;
        if (*len + need >= cap) {
            builtin_append_trunc_mark(buf, cap, *len, "\n[search truncated]");
            break;
        }
        int w = snprintf(buf + *len, cap - *len, "[%d] %s\n    %s\n    %s\n", count + 1, title,
                         url, snip ? snip : "");
        if (w < 0)
            break;
        if ((size_t)w >= cap - *len) {
            *len = cap - 1;
            break;
        }
        *len += (size_t)w;
        count++;
    }
    cJSON_Delete(root);
    return count;
}
