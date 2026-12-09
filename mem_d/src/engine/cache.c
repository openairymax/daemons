/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cache.c
 * @brief 语义缓存实现（见 cache.h）。
 *
 * 存储：自包含哈希表（exact_key 链地址法），无外部存储依赖，
 * 与 mem_d records 引擎解耦（缓存为易失层，重启可重建）。
 * 淘汰：TTL 过期优先，其次按 access_count 升序 / last_access 最旧（LRU）。
 * 命名空间（N-6）：可选 cache_ns 只参与精确键与 L1 作用域过滤；为空时
 * 键输入与旧版逐字节一致。
 */

#include "cache.h"
#include "airy_memory.h"
#include "error.h"
#include "log_sanitizer.h"
#include "platform.h"
#include "token.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CACHE_HASH_BUCKETS 512
#define CACHE_ID_HEX 32
#define SHA256_HEX 64
#define DEFAULT_MAX_ENTRIES 4096UL
#define DEFAULT_MAX_BYTES (64UL * 1024UL * 1024UL)
#define DEFAULT_TTL_MS 3600000ULL
#define DEFAULT_THRESHOLD 0.85

/* ─── SHA-256（自包含，标准实现） ─────────────────────────────────────── */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} sha256_ctx_t;

static const uint32_t SHA256_K[64] = {
    0x428a2f98UL, 0x71374491UL, 0xb5c0fbcfUL, 0xe9b5dba5UL, 0x3956c25bUL,
    0x59f111f1UL, 0x923f82a4UL, 0xab1c5ed5UL, 0xd807aa98UL, 0x12835b01UL,
    0x243185beUL, 0x550c7dc3UL, 0x72be5d74UL, 0x80deb1feUL, 0x9bdc06a7UL,
    0xc19bf174UL, 0xe49b69c1UL, 0xefbe4786UL, 0x0fc19dc6UL, 0x240ca1ccUL,
    0x2de92c6fUL, 0x4a7484aaUL, 0x5cb0a9dcUL, 0x76f988daUL, 0x983e5152UL,
    0xa831c66dUL, 0xb00327c8UL, 0xbf597fc7UL, 0xc6e00bf3UL, 0xd5a79147UL,
    0x06ca6351UL, 0x14292967UL, 0x27b70a85UL, 0x2e1b2138UL, 0x4d2c6dfcUL,
    0x53380d13UL, 0x650a7354UL, 0x766a0abbUL, 0x81c2c92eUL, 0x92722c85UL,
    0xa2bfe8a1UL, 0xa81a664bUL, 0xc24b8b70UL, 0xc76c51a3UL, 0xd192e819UL,
    0xd6990624UL, 0xf40e3585UL, 0x106aa070UL, 0x19a4c116UL, 0x1e376c08UL,
    0x2748774cUL, 0x34b0bcb5UL, 0x391c0cb3UL, 0x4ed8aa4aUL, 0x5b9cca4fUL,
    0x682e6ff3UL, 0x748f82eeUL, 0x78a5636fUL, 0x84c87814UL, 0x8cc70208UL,
    0x90befffaUL, 0xa4506cebUL, 0xbef9a3f7UL, 0xc67178f2UL};

#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_transform(sha256_ctx_t *ctx, const uint8_t data[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    uint32_t t1, t2;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)data[i * 4] << 24) | ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) | (uint32_t)data[i * 4 + 3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROTR(w[i - 15], 7) ^ ROTR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROTR(w[i - 2], 17) ^ ROTR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = ctx->state[0]; b = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
    e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];

    for (i = 0; i < 64; i++) {
        uint32_t S1 = ROTR(e, 6) ^ ROTR(e, 11) ^ ROTR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t S0 = ROTR(a, 2) ^ ROTR(a, 13) ^ ROTR(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        t2 = S0 + maj;
        t1 = h + S1 + ch + SHA256_K[i] + w[i];
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(sha256_ctx_t *ctx)
{
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667UL;
    ctx->state[1] = 0xbb67ae85UL;
    ctx->state[2] = 0x3c6ef372UL;
    ctx->state[3] = 0xa54ff53aUL;
    ctx->state[4] = 0x510e527fUL;
    ctx->state[5] = 0x9b05688cUL;
    ctx->state[6] = 0x1f83d9abUL;
    ctx->state[7] = 0x5be0cd19UL;
}

static void sha256_update(sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void sha256_final(sha256_ctx_t *ctx, uint8_t hash[32])
{
    size_t i;
    uint64_t bitlen = ctx->bitlen + (uint64_t)ctx->datalen * 8;

    ctx->data[ctx->datalen++] = 0x80;
    if (ctx->datalen > 56) {
        while (ctx->datalen < 64)
            ctx->data[ctx->datalen++] = 0;
        sha256_transform(ctx, ctx->data);
        ctx->datalen = 0;
    }
    while (ctx->datalen < 56)
        ctx->data[ctx->datalen++] = 0;
    for (i = 0; i < 8; i++)
        ctx->data[63 - i] = (uint8_t)(bitlen >> (i * 8));
    sha256_transform(ctx, ctx->data);

    for (i = 0; i < 32; i++)
        hash[i] = (uint8_t)(ctx->state[i >> 2] >> (24 - (i & 3) * 8));
}

static void sha256_hex(const char *input, char out_hex[SHA256_HEX + 1])
{
    sha256_ctx_t ctx;
    uint8_t digest[32];
    static const char hex[] = "0123456789abcdef";
    int i;

    sha256_init(&ctx);
    sha256_update(&ctx, (const uint8_t *)input, strlen(input));
    sha256_final(&ctx, digest);

    for (i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
}

/* ─── 缓存条目与表 ─────────────────────────────────────────────────────── */

typedef struct cache_entry {
    char cache_id[CACHE_ID_HEX + 1];
    char exact_key[SHA256_HEX + 1];
    char *text;
    char *response;
    char *model_id;
    char *cache_ns;        /* N-6 作用域；旧条目为空串 */
    uint64_t created_at;   /* monotonic ns */
    uint64_t ttl_ms;       /* 0 = 不过期 */
    uint64_t last_access;  /* monotonic ns */
    size_t access_count;
    size_t bytes;
    struct cache_entry *next; /* 链地址法 */
} cache_entry_t;

struct mem_cache {
    cache_entry_t *buckets[CACHE_HASH_BUCKETS];
    size_t count;
    size_t max_entries;
    size_t max_bytes;
    size_t bytes;
    uint64_t default_ttl_ms;
    double semantic_threshold;
    size_t hits;
    size_t misses;
    size_t evictions;
    uint64_t monotonic_seed;
    unsigned long seq;
};

static uint64_t cache_hash64(const char *s)
{
    uint64_t h = 1469598103934665603ULL; /* FNV-1a */
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static cache_entry_t *entry_find_exact(mem_cache_t *cache, const char *exact_key)
{
    uint64_t h = cache_hash64(exact_key) % CACHE_HASH_BUCKETS;
    for (cache_entry_t *e = cache->buckets[h]; e; e = e->next) {
        if (strcmp(e->exact_key, exact_key) == 0)
            return e;
    }
    return NULL;
}

/* ─── 语义相似度（L1） ─────────────────────────────────────────────────── */

/* 简单 token 化：ASCII 按 [^a-z0-9] 分割（小写），CJK 单字一个 token */
typedef struct {
    char **tokens;
    size_t count;
    size_t cap;
} token_set_t;

/* 追加 token：容量不足即倍增；strdup 失败丢弃该 token。满标后不再收集
 * （倍增失败，避免产出残缺集合）。 */
typedef struct {
    token_set_t *set;
    int full;
} token_fill_t;

static void token_fill_visit(void *ud, const char *token)
{
    token_fill_t *f = (token_fill_t *)ud;
    token_set_t *s = f->set;
    if (f->full)
        return;
    if (s->count == s->cap) {
        size_t ncap = s->cap * 2;
        char **nt = AIRY_REALLOC(s->tokens, sizeof(char *) * ncap);
        if (!nt) {
            f->full = 1;
            return;
        }
        s->tokens = nt;
        s->cap = ncap;
    }
    char *dup = AIRY_STRDUP(token);
    if (dup)
        s->tokens[s->count++] = dup;
}

static void token_set_build(const char *text, token_set_t *out)
{
    AIRY_MEMSET(out, 0, sizeof(*out));
    out->cap = 64;
    out->tokens = AIRY_MALLOC(sizeof(char *) * out->cap);
    token_fill_t f = {out, out->tokens == NULL};
    if (out->tokens)
        airy_words_scan(text, strlen(text), token_fill_visit, &f);
}

static void token_set_free(token_set_t *set)
{
    for (size_t i = 0; i < set->count; i++)
        AIRY_FREE(set->tokens[i]);
    AIRY_FREE(set->tokens);
    set->tokens = NULL;
    set->count = 0;
    set->cap = 0;
}

static int token_contains(const token_set_t *set, const char *tok)
{
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->tokens[i], tok) == 0)
            return 1;
    }
    return 0;
}

/* 得分 = 0.8*jaccard + 0.2*长度比；两者任一过低直接压低得分防误命中 */
static double semantic_score(const char *a, const char *b)
{
    token_set_t sa, sb;
    size_t inter = 0, uni = 0;
    size_t la = strlen(a), lb = strlen(b);
    double jaccard, len_ratio;

    if (la == 0 || lb == 0)
        return 0.0;

    token_set_build(a, &sa);
    token_set_build(b, &sb);

    if (sa.count == 0 && sb.count == 0) {
        token_set_free(&sa);
        token_set_free(&sb);
        return 0.0;
    }
    if (sa.count == 0 || sb.count == 0) {
        token_set_free(&sa);
        token_set_free(&sb);
        return 0.0;
    }

    for (size_t i = 0; i < sa.count; i++) {
        if (token_contains(&sb, sa.tokens[i]))
            inter++;
    }
    uni = sa.count + sb.count - inter;
    jaccard = uni > 0 ? (double)inter / (double)uni : 0.0;
    len_ratio = la < lb ? (double)la / (double)lb : (double)lb / (double)la;

    token_set_free(&sa);
    token_set_free(&sb);

    return 0.8 * jaccard + 0.2 * len_ratio;
}

/* ─── 生命周期 ─────────────────────────────────────────────────────────── */

mem_cache_t *mem_cache_create(size_t max_entries, size_t max_bytes,
                              uint64_t default_ttl_ms, double semantic_threshold)
{
    mem_cache_t *cache = AIRY_CALLOC(1, sizeof(mem_cache_t));
    if (!cache)
        return NULL;
    cache->max_entries = max_entries > 0 ? max_entries : DEFAULT_MAX_ENTRIES;
    cache->max_bytes = max_bytes > 0 ? max_bytes : DEFAULT_MAX_BYTES;
    cache->default_ttl_ms = default_ttl_ms > 0 ? default_ttl_ms : DEFAULT_TTL_MS;
    cache->semantic_threshold = semantic_threshold > 0.0 && semantic_threshold <= 1.0
                                    ? semantic_threshold
                                    : DEFAULT_THRESHOLD;
    cache->seq = 0;
    /* 一次性播种 rand()（cache_id_gen 使用），避免进程内全部 cache_id 可预测 */
    {
        static int seeded;
        if (!seeded) {
            srand((unsigned int)(airy_time_ns() ^ (uint64_t)(uintptr_t)cache));
            seeded = 1;
        }
    }
    return cache;
}

void mem_cache_destroy(mem_cache_t *cache)
{
    if (!cache)
        return;
    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        cache_entry_t *e = cache->buckets[i];
        while (e) {
            cache_entry_t *next = e->next;
            AIRY_FREE(e->text);
            AIRY_FREE(e->response);
            AIRY_FREE(e->model_id);
            AIRY_FREE(e->cache_ns);
            AIRY_FREE(e);
            e = next;
        }
    }
    AIRY_FREE(cache);
}

static void entry_unlink(mem_cache_t *cache, cache_entry_t *prev, cache_entry_t *e)
{
    uint64_t h = cache_hash64(e->exact_key) % CACHE_HASH_BUCKETS;
    if (prev)
        prev->next = e->next;
    else
        cache->buckets[h] = e->next;
    cache->bytes -= e->bytes;
    cache->count--;
    cache->evictions++;
    AIRY_FREE(e->text);
    AIRY_FREE(e->response);
    AIRY_FREE(e->model_id);
    AIRY_FREE(e->cache_ns);
    AIRY_FREE(e);
}

/* 过期判断：ttl_ms 转 ns 时防 uint64 溢出（饱和为 UINT64_MAX） */
static int entry_expired(const cache_entry_t *e, uint64_t now)
{
    uint64_t ttl_ns;

    if (e->ttl_ms == 0)
        return 0;
    if (e->ttl_ms > (UINT64_MAX / 1000000ULL))
        ttl_ns = UINT64_MAX;
    else
        ttl_ns = e->ttl_ms * 1000000ULL;
    return now - e->created_at >= ttl_ns;
}

/* 淘汰：先过期，再按 access_count 升序 + last_access 最旧（LRU） */
static void cache_evict(mem_cache_t *cache)
{
    uint64_t now = airy_time_ns();

    /* 1) TTL 过期 */
    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        cache_entry_t *prev = NULL;
        cache_entry_t *e = cache->buckets[i];
        while (e) {
            if (entry_expired(e, now)) {
                cache_entry_t *victim = e;
                e = e->next;
                entry_unlink(cache, prev, victim);
                continue;
            }
            prev = e;
            e = e->next;
        }
    }

    /* 2) 容量超限 → LRU（access_count 最小 + last_access 最旧）。
     *    用「>」而非「>=」：put 后 count 至多 max_entries+1，淘汰恰好
     *    降到上限即可；若用 >=，count==上限时（不满但等于）也会触发并
     *    继续超量淘汰（count=上限+1 时一次淘汰多个）。 */
    while (cache->count > cache->max_entries ||
           (cache->max_bytes > 0 && cache->bytes > cache->max_bytes)) {
        cache_entry_t *victim = NULL, *vprev = NULL;
        for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
            cache_entry_t *prev = NULL; /* 每 bucket 重置：victim 前驱只在同链内有效 */
            cache_entry_t *e = cache->buckets[i];
            while (e) {
                if (!victim || e->access_count < victim->access_count ||
                    (e->access_count == victim->access_count && e->last_access < victim->last_access)) {
                    victim = e;
                    vprev = prev;
                }
                prev = e;
                e = e->next;
            }
        }
        if (!victim)
            break;
        entry_unlink(cache, vprev, victim);
    }
}

static void cache_id_gen(mem_cache_t *cache, char out[CACHE_ID_HEX + 1])
{
    uint64_t now = airy_time_ns();
    uint64_t r = (uint64_t)rand() ^ (uint64_t)(uintptr_t)cache;
    snprintf(out, CACHE_ID_HEX + 1, "%08x%08x%08x%08x",
             (uint32_t)(now & 0xFFFFFFFFUL), (uint32_t)((now >> 32) & 0xFFFFFFFFUL),
             (uint32_t)(r & 0xFFFFFFFFUL), (uint32_t)((unsigned long)++cache->seq & 0xFFFFFFFFUL));
}

/* ─── B5-3 缓存准入（fail-closed） ──────────────────────────────────── */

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

/* 精确键派生唯一来源：SHA-256("text|model_id[|cache_ns]")，put/get 共用。
 * cache_ns 为空时输入与旧键逐字节一致，老缓存条目不失效（N-6）。 */
static int cache_key_build(const char *text, const char *model_id, const char *cache_ns,
                           char out[SHA256_HEX + 1])
{
    size_t tl = strlen(text), ml = strlen(model_id);
    size_t nl = (cache_ns && cache_ns[0]) ? strlen(cache_ns) : 0;
    size_t len = tl + ml + 2 + (nl ? nl + 1 : 0);
    char *key_src = AIRY_MALLOC(len);
    if (!key_src)
        return AIRY_ERR_OUT_OF_MEMORY;
    AIRY_MEMCPY(key_src, text, tl);
    key_src[tl] = '|';
    AIRY_MEMCPY(key_src + tl + 1, model_id, ml);
    if (nl) {
        key_src[tl + ml + 1] = '|';
        AIRY_MEMCPY(key_src + tl + ml + 2, cache_ns, nl + 1);
    } else {
        key_src[tl + ml + 1] = '\0';
    }
    sha256_hex(key_src, out);
    AIRY_FREE(key_src);
    return AIRY_SUCCESS;
}

/* get 的四路输出参数：集中装载后整体传递，避免每个子件重复展开。 */
typedef struct {
    int *hit;
    double *score;
    char **cache_id;
    char **response;
} cache_out_t;

/* 按条目自身键定位同桶前驱并摘链：同键覆盖与过期清理共用。 */
static void cache_unlink(mem_cache_t *cache, cache_entry_t *e)
{
    uint64_t h = cache_hash64(e->exact_key) % CACHE_HASH_BUCKETS;
    cache_entry_t *prev = NULL;
    cache_entry_t *cur = cache->buckets[h];

    while (cur && cur != e) {
        prev = cur;
        cur = cur->next;
    }
    entry_unlink(cache, prev, e);
}

static void cache_out(cache_out_t *out, int hit, double score, const cache_entry_t *e)
{
    if (out->hit)
        *out->hit = hit;
    if (out->score)
        *out->score = score;
    if (out->cache_id)
        *out->cache_id = e ? AIRY_STRDUP(e->cache_id) : NULL;
    if (out->response)
        *out->response = e ? AIRY_STRDUP(e->response) : NULL;
}

/* 命中记账 + 结果回填：精确层与语义层共用，防止两处计数漂移。 */
static void cache_hit(mem_cache_t *cache, cache_entry_t *e, double score,
                      uint64_t now, cache_out_t *out)
{
    e->access_count++;
    e->last_access = now;
    cache->hits++;
    cache_out(out, 1, score, e);
}

enum { CACHE_MISS, CACHE_STALE, CACHE_FOUND };

/* 精确层：未命中给 CACHE_MISS；命中但过期则就地摘链给 CACHE_STALE。 */
static int cache_l0(mem_cache_t *cache, const char *key, uint64_t now,
                    cache_entry_t **out)
{
    cache_entry_t *e = entry_find_exact(cache, key);

    if (!e)
        return CACHE_MISS;
    if (entry_expired(e, now)) {
        cache_unlink(cache, e);
        return CACHE_STALE;
    }
    *out = e;
    return CACHE_FOUND;
}

/* 语义层：只在同作用域、同模型、未过期条目里取最高分；他作用域条目整体
 * 不可见（旧条目只对缺省作用域的请求可见），避免换版后旧结果被语义命中
 * （N-6）。过期条目留给 cache_evict 统一清理，不在此摘链。 */
static cache_entry_t *cache_l1(mem_cache_t *cache, const char *text,
                               const char *model_id, const char *cache_ns,
                               uint64_t now, double thr, double *out_score)
{
    const char *ns = (cache_ns && cache_ns[0]) ? cache_ns : "";
    cache_entry_t *best_e = NULL;
    double best = 0.0;

    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        for (cache_entry_t *cur = cache->buckets[i]; cur; cur = cur->next) {
            double s;

            if (strcmp(cur->model_id, model_id) != 0 || strcmp(cur->cache_ns, ns) != 0 ||
                entry_expired(cur, now))
                continue;
            s = semantic_score(text, cur->text);
            if (s > best) {
                best = s;
                best_e = cur;
            }
        }
    }
    if (!best_e || best < thr)
        return NULL;
    *out_score = best;
    return best_e;
}

/* 写入唯一实现：cache_ns 参与精确键派生并随条目存储，供 L1 作用域过滤
 * 使用；ns 为空即旧键（N-6）。 */
static int cache_put_impl(mem_cache_t *cache, const char *text, const char *response,
                          const char *model_id, const char *cache_ns, uint64_t ttl_ms,
                          char **out_cache_id, char **out_exact_key)
{
    const char *ns = (cache_ns && cache_ns[0]) ? cache_ns : "";
    char exact_key[SHA256_HEX + 1];
    char cache_id[CACHE_ID_HEX + 1];
    cache_entry_t *e;
    uint64_t h;

    if (!cache || !text || !response || !model_id)
        return AIRY_ERR_INVALID_PARAM;

    if (cache_key_build(text, model_id, ns, exact_key) != AIRY_SUCCESS)
        return AIRY_ERR_OUT_OF_MEMORY;

    /* 同键覆盖：删除旧条目再插入（保持 LRU 语义） */
    if ((e = entry_find_exact(cache, exact_key)) != NULL)
        cache_unlink(cache, e);

    e = AIRY_CALLOC(1, sizeof(cache_entry_t));
    if (!e)
        return AIRY_ERR_OUT_OF_MEMORY;
    e->text = AIRY_STRDUP(text);
    e->response = AIRY_STRDUP(response);
    e->model_id = AIRY_STRDUP(model_id);
    e->cache_ns = AIRY_STRDUP(ns);
    if (!e->text || !e->response || !e->model_id || !e->cache_ns) {
        AIRY_FREE(e->text);
        AIRY_FREE(e->response);
        AIRY_FREE(e->model_id);
        AIRY_FREE(e->cache_ns);
        AIRY_FREE(e);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    AIRY_STRNCPY_TERM(e->exact_key, exact_key, SHA256_HEX + 1);
    cache_id_gen(cache, cache_id);
    AIRY_STRNCPY_TERM(e->cache_id, cache_id, sizeof(e->cache_id));
    e->created_at = airy_time_ns();
    e->last_access = e->created_at;
    e->access_count = 0;
    e->ttl_ms = ttl_ms > 0 ? ttl_ms : cache->default_ttl_ms;
    e->bytes = strlen(text) + strlen(response) + strlen(model_id) + strlen(ns);

    h = cache_hash64(exact_key) % CACHE_HASH_BUCKETS;
    e->next = cache->buckets[h];
    cache->buckets[h] = e;
    cache->count++;
    cache->bytes += e->bytes;

    /* cache_evict 可能把刚插入的 e（access_count=0、最旧）淘汰并释放，
     * 因此出参使用插入前保存的栈上副本，不能再解引用 e。 */
    cache_evict(cache);

    if (out_cache_id)
        *out_cache_id = AIRY_STRDUP(cache_id);
    if (out_exact_key)
        *out_exact_key = AIRY_STRDUP(exact_key);
    return AIRY_SUCCESS;
}

int mem_cache_put(mem_cache_t *cache, const char *text, const char *response,
                  const char *model_id, uint64_t ttl_ms,
                  char **out_cache_id, char **out_exact_key)
{
    return cache_put_impl(cache, text, response, model_id, NULL, ttl_ms, out_cache_id,
                          out_exact_key);
}

int mem_cache_putns(mem_cache_t *cache, const char *text, const char *response,
                    const char *model_id, const char *cache_ns, uint64_t ttl_ms,
                    char **out_cache_id, char **out_exact_key)
{
    return cache_put_impl(cache, text, response, model_id, cache_ns, ttl_ms, out_cache_id,
                          out_exact_key);
}

/* 查询唯一实现：L0 精确键与 L1 语义层均按同一作用域判定（N-6）。 */
static int cache_get_impl(mem_cache_t *cache, const char *text, const char *model_id,
                          const char *cache_ns, double threshold, int *out_hit,
                          double *out_score, char **out_cache_id, char **out_response)
{
    cache_out_t out = {out_hit, out_score, out_cache_id, out_response};
    char exact_key[SHA256_HEX + 1];
    cache_entry_t *e = NULL;
    uint64_t now;
    double thr;
    double score = 0.0;
    int state;

    cache_out(&out, 0, 0.0, NULL);
    if (!cache || !text || !model_id) {
        if (cache)
            cache->misses++;
        return AIRY_ERR_INVALID_PARAM;
    }

    now = airy_time_ns();
    thr = threshold > 0.0 && threshold <= 1.0 ? threshold : cache->semantic_threshold;

    if (cache_key_build(text, model_id, cache_ns, exact_key) != AIRY_SUCCESS)
        return AIRY_ERR_OUT_OF_MEMORY;

    state = cache_l0(cache, exact_key, now, &e);
    if (state == CACHE_FOUND) {
        cache_hit(cache, e, 1.0, now, &out);
        return AIRY_SUCCESS;
    }
    if (state == CACHE_STALE) {
        cache->misses++;
        return AIRY_SUCCESS;
    }

    e = cache_l1(cache, text, model_id, cache_ns, now, thr, &score);
    if (!e) {
        cache->misses++;
        return AIRY_SUCCESS;
    }
    cache_hit(cache, e, score, now, &out);
    return AIRY_SUCCESS;
}

int mem_cache_get(mem_cache_t *cache, const char *text, const char *model_id,
                  double threshold, int *out_hit, double *out_score,
                  char **out_cache_id, char **out_response)
{
    return cache_get_impl(cache, text, model_id, NULL, threshold, out_hit, out_score,
                          out_cache_id, out_response);
}

int mem_cache_getns(mem_cache_t *cache, const char *text, const char *model_id,
                    const char *cache_ns, double threshold, int *out_hit,
                    double *out_score, char **out_cache_id, char **out_response)
{
    return cache_get_impl(cache, text, model_id, cache_ns, threshold, out_hit, out_score,
                          out_cache_id, out_response);
}

int mem_cache_del(mem_cache_t *cache, const char *cache_id, int *out_deleted)
{
    if (out_deleted) *out_deleted = 0;
    if (!cache || !cache_id)
        return AIRY_ERR_INVALID_PARAM;

    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        cache_entry_t *prev = NULL;
        cache_entry_t *e = cache->buckets[i];
        while (e) {
            if (strcmp(e->cache_id, cache_id) == 0) {
                cache_entry_t *victim = e;
                e = e->next;
                entry_unlink(cache, prev, victim);
                if (out_deleted) *out_deleted = 1;
                return AIRY_SUCCESS;
            }
            prev = e;
            e = e->next;
        }
    }
    return AIRY_SUCCESS;
}

void mem_cache_stats(mem_cache_t *cache, mem_cache_stats_t *out)
{
    size_t total = 0;
    if (!cache || !out)
        return;
    for (int i = 0; i < CACHE_HASH_BUCKETS; i++) {
        for (cache_entry_t *e = cache->buckets[i]; e; e = e->next)
            total += e->bytes;
    }
    out->entries = cache->count;
    out->hits = cache->hits;
    out->misses = cache->misses;
    out->hit_rate = (cache->hits + cache->misses) > 0
                        ? (double)cache->hits / (double)(cache->hits + cache->misses)
                        : -1.0; /* 无样本 → 不可用，不得伪零（§2.1-6） */
    out->evictions = cache->evictions;
    out->bytes = total;
}
