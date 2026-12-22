// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_loop_seed.c
 * @brief Agent run 循环恢复种子域：历史判定、轮次边界与 resume_token 编解码。
 *
 * 统一维护续跑边界（历史消息判定、preamble 轮次边界、步数拟合截断）与
 * base64url 令牌的打包/解析/收敛，避免暂停与恢复两侧契约漂移。
 */

#include "agent_run_loop_internal.h"

#include "io.h"
#include "platform_misc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

/* 历史判定只看非 system 消息：工具契约与记忆上下文由机制侧注入，
 * 不构成「本次请求携带了历史」。 */
static int run_has_turns(const cJSON *msgs)
{
    const cJSON *m = NULL;

    cJSON_ArrayForEach(m, msgs)
    {
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)m, "role"));
        if (role && strcmp(role, "system") != 0)
            return 1;
    }
    return 0;
}

/* 首条 system：工具路径锚点契约（缺陷 #4）声明 fs_* 与 shell_run 的相对
 * 路径以 tool_d 工作目录为基准、回执回显绝对路径；0.1.18 B1 轮次归属约束
 * 仅在携带历史时合并入同一条，防止模型把多轮历史当作同一篇待续写文本。 */
static void run_preamble(cJSON *msgs)
{
    static const char base[] =
        "【工具路径契约】文件类工具（fs_*）与 shell_run 的相对路径以工具"
        "服务（tool_d）的工作目录为解析基准；工具结果回执会回显解析后的"
        "绝对路径。";
    static const char boundary[] =
        "【轮次边界】本次请求携带了历史消息。历史消息仅供指代消解与背景"
        "理解；你的回答必须直接回应最后一条用户消息。若历史主题与最后"
        "一条用户消息不一致，以最后一条用户消息为准，禁止延续历史主题"
        "作答，禁止续写历史中未完成的回答。";
    static const char toolmake[] =
        "【自制工具】同类处理若已重复出现，优先调用 tool_create 把脚本沉淀"
        "为具名工具（脚本必须以 #! 开头，参数以 JSON 形式作为 $1 传入），"
        "它在下一轮即可按名调用，避免反复手写等价 shell 命令。";
    /* 0.1.21 手册 C：本机环境契约。演示环境为离线/内网，模型若默认
     * 联网下载或假设桌面路径，会在第一步就失败。条款只给通用判定方法，
     * 不写死任何用户名或机器路径。 */
    static const char env_contract[] =
        "【本机环境】涉及软件安装或系统配置时：优先使用用户已提供的本机"
        "安装包（先看用户给出的绝对路径；未给出时再查 ~/rpmbuild/RPMS 等"
        "本机目录），不要默认联网下载；需要 root 的动作走 shell_run 的 "
        "privileged=true 或 priv_exec（程序限 dnf/rpm/systemctl），不要裸用"
        " sudo；完成后用 rpm -q 或 systemctl status 验证再报告。桌面目录以"
        " `xdg-user-dir DESKTOP` 的输出为准，不要假设 ~/Desktop 存在。";
    cJSON *sys = cJSON_CreateObject();
    if (!sys)
        return;
    /* 0.1.21：四条契约合计已超过 1 KiB（中文按 UTF-8 三字节计），原
     * 1024 缓冲会静默截断尾部条款，等于条款随机失效。 */
    char content[4096];
    snprintf(content, sizeof(content), "%s%s%s%s", base, toolmake, env_contract,
             run_has_turns(msgs) ? boundary : "");
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", content);
    cJSON_InsertItemInArray(msgs, 0, sys);
}

/* ---- 续跑令牌完整性：HMAC-SHA256 签名 ----
 *
 * 旧令牌只是 base64url(JSON)，任何客户端都能改写步骤摘要与待续目标后
 * 重新编码，服务端无法区分合法断点与伪造上下文。这里给令牌追加固定
 * 22 字符（16 字节）base64url MAC：`<payload_b64><mac_b64>`，两者都在
 * URL 安全字母表内，不改动既有 token 形状约定（无 '.'、'/'、'='）。
 * 密钥优先取 AIRY_RESUME_SECRET（>=16 字节，供多实例/测试共享），否则
 * 落盘到数据目录 `agentrt/state/resume_secret`（首次随机生成、0600），
 * 重启后仍可校验旧令牌；数据目录不可用时退化为进程内随机密钥。 */
#define RESUME_MAC_LEN 16
#define RESUME_MAC_B64_LEN 22
#define RESUME_KEY_LEN 32

typedef struct {
    uint32_t h[8];
    uint64_t total;
    unsigned char buf[64];
    size_t fill;
} rsha_ctx_t;

static uint32_t rsha_rotr(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static void rsha_block(rsha_ctx_t *c, const unsigned char *p)
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
        0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
        0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
        0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rsha_rotr(w[i - 15], 7) ^ rsha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rsha_rotr(w[i - 2], 17) ^ rsha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], d0 = c->h[2], d1 = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rsha_rotr(e, 6) ^ rsha_rotr(e, 11) ^ rsha_rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + s1 + ch + k[i] + w[i];
        uint32_t s0 = rsha_rotr(a, 2) ^ rsha_rotr(a, 13) ^ rsha_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & d0) ^ (b & d0);
        uint32_t t2 = s0 + maj;
        hh = g;
        g = f;
        f = e;
        e = d1 + t1;
        d1 = d0;
        d0 = b;
        b = a;
        a = t1 + t2;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += d0;
    c->h[3] += d1;
    c->h[4] += e;
    c->h[5] += f;
    c->h[6] += g;
    c->h[7] += hh;
}

static void rsha_init(rsha_ctx_t *c)
{
    c->h[0] = 0x6a09e667u;
    c->h[1] = 0xbb67ae85u;
    c->h[2] = 0x3c6ef372u;
    c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu;
    c->h[5] = 0x9b05688cu;
    c->h[6] = 0x1f83d9abu;
    c->h[7] = 0x5be0cd19u;
    c->total = 0;
    c->fill = 0;
}

static void rsha_update(rsha_ctx_t *c, const unsigned char *data, size_t n)
{
    c->total += (uint64_t)n;
    while (n > 0) {
        size_t take = 64 - c->fill;
        if (take > n)
            take = n;
        __builtin_memcpy(c->buf + c->fill, data, take);
        c->fill += take;
        data += take;
        n -= take;
        if (c->fill == 64) {
            rsha_block(c, c->buf);
            c->fill = 0;
        }
    }
}

static void rsha_final(rsha_ctx_t *c, unsigned char out[32])
{
    uint64_t bits = c->total * 8u;
    unsigned char pad = 0x80;
    rsha_update(c, &pad, 1);
    unsigned char zero = 0;
    while (c->fill != 56)
        rsha_update(c, &zero, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; i++)
        len[i] = (unsigned char)(bits >> (56 - i * 8));
    rsha_update(c, len, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(c->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)c->h[i];
    }
}

static void rsha_hash(const unsigned char *data, size_t n, unsigned char out[32])
{
    rsha_ctx_t c;
    rsha_init(&c);
    rsha_update(&c, data, n);
    rsha_final(&c, out);
}

static void resume_hmac(const unsigned char *key, size_t klen, const unsigned char *msg,
                        size_t len, unsigned char out[32])
{
    unsigned char k[64];
    __builtin_memset(k, 0, sizeof(k));
    if (klen > sizeof(k))
        rsha_hash(key, klen, k);
    else
        __builtin_memcpy(k, key, klen);
    unsigned char ipad[64], opad[64], ih[32];
    for (int i = 0; i < 64; i++) {
        ipad[i] = (unsigned char)(k[i] ^ 0x36);
        opad[i] = (unsigned char)(k[i] ^ 0x5c);
    }
    rsha_ctx_t c;
    rsha_init(&c);
    rsha_update(&c, ipad, 64);
    rsha_update(&c, msg, len);
    rsha_final(&c, ih);
    rsha_init(&c);
    rsha_update(&c, opad, 64);
    rsha_update(&c, ih, 32);
    rsha_final(&c, out);
}

static int resume_mac_equal(const char *a, const char *b, size_t n)
{
    unsigned char d = 0;
    for (size_t i = 0; i < n; i++)
        d |= (unsigned char)((unsigned char)a[i] ^ (unsigned char)b[i]);
    return d == 0;
}

static airy_once_t g_resume_key_once = AIRY_ONCE_INIT;
static unsigned char g_resume_key[RESUME_KEY_LEN];

static int resume_hex_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int resume_hex_decode(const char *hex, unsigned char *out, size_t n)
{
    if (!hex || strlen(hex) != n * 2)
        return -1;
    for (size_t i = 0; i < n; i++) {
        int hi = resume_hex_val(hex[i * 2]);
        int lo = resume_hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

static int resume_secret_path(char *buf, size_t cap)
{
    const char *root = airy_data_dir();
    if (!root || !root[0])
        return -1;
    int w = snprintf(buf, cap, "%s/agentrt/state/resume_secret", root);
    return (w > 0 && (size_t)w < cap) ? 0 : -1;
}

static int resume_secret_load(unsigned char key[RESUME_KEY_LEN])
{
    char path[AIRY_PATH_MAX];
    char *buf = NULL;
    if (resume_secret_path(path, sizeof(path)) != 0)
        return -1;
    if (airy_io_read_file(path, &buf, NULL) != 0)
        return -1;
    size_t len = buf ? strlen(buf) : 0;
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' '))
        buf[--len] = '\0';
    int rc = resume_hex_decode(buf, key, RESUME_KEY_LEN);
    AIRY_FREE(buf);
    return rc;
}

static void resume_secret_store(const unsigned char key[RESUME_KEY_LEN])
{
    char path[AIRY_PATH_MAX];
    char dir[AIRY_PATH_MAX];
    char hex[RESUME_KEY_LEN * 2 + 1];
    const char *root = airy_data_dir();
    if (!root || !root[0] || resume_secret_path(path, sizeof(path)) != 0)
        return;
    int w = snprintf(dir, sizeof(dir), "%s/agentrt/state", root);
    if (w <= 0 || (size_t)w >= sizeof(dir))
        return;
    if (airy_io_mkdir_p(dir, 0700) != 0)
        return;
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < RESUME_KEY_LEN; i++) {
        hex[i * 2] = digits[key[i] >> 4];
        hex[i * 2 + 1] = digits[key[i] & 0x0f];
    }
    hex[RESUME_KEY_LEN * 2] = '\0';
    if (airy_io_write_file(path, hex, RESUME_KEY_LEN * 2) == 0) {
#ifndef _WIN32
        (void)chmod(path, 0600);
#endif
    }
}

static void resume_key_init(void)
{
    const char *env = getenv("AIRY_RESUME_SECRET");
    if (env && strlen(env) >= 16) {
        rsha_hash((const unsigned char *)env, strlen(env), g_resume_key);
        return;
    }
    if (resume_secret_load(g_resume_key) == 0)
        return;
    if (airy_random_bytes(g_resume_key, sizeof(g_resume_key)) != 0) {
        char seed[96];
        snprintf(seed, sizeof(seed), "airy-resume-%llu-%p", (unsigned long long)time(NULL),
                 (void *)&seed);
        rsha_hash((const unsigned char *)seed, strlen(seed), g_resume_key);
    }
    resume_secret_store(g_resume_key);
}

static const unsigned char *resume_key(void)
{
    airy_call_once(&g_resume_key_once, resume_key_init);
    return g_resume_key;
}

/* 给已编码的 payload 追加 base64url MAC；失败返回 NULL。 */
static char *resume_sign(const char *payload_b64)
{
    if (!payload_b64)
        return NULL;
    unsigned char mac[32];
    resume_hmac(resume_key(), RESUME_KEY_LEN, (const unsigned char *)payload_b64,
                strlen(payload_b64), mac);
    char *tag = run_b64url(mac, RESUME_MAC_LEN);
    if (!tag)
        return NULL;
    size_t plen = strlen(payload_b64);
    size_t tlen = strlen(tag);
    char *out = (char *)AIRY_MALLOC(plen + tlen + 1);
    if (out) {
        __builtin_memcpy(out, payload_b64, plen);
        __builtin_memcpy(out + plen, tag, tlen + 1);
    }
    AIRY_FREE(tag);
    return out;
}

static int resume_verify(const char *tok)
{
    size_t len = strlen(tok);
    if (len <= RESUME_MAC_B64_LEN)
        return -1;
    size_t plen = len - RESUME_MAC_B64_LEN;
    unsigned char mac[32];
    resume_hmac(resume_key(), RESUME_KEY_LEN, (const unsigned char *)tok, plen, mac);
    char *exp = run_b64url(mac, RESUME_MAC_LEN);
    if (!exp)
        return -1;
    int ok = strlen(exp) == RESUME_MAC_B64_LEN &&
             resume_mac_equal(exp, tok + plen, RESUME_MAC_B64_LEN);
    AIRY_FREE(exp);
    return ok ? 0 : -1;
}

/* base64url 反解：接受无填充（与 emit 一致）也接受尾部 '='；非法字符、
 * 超容或空输入一律失败，坏令牌不得被当成有效断点。 */
static int run_unb64url(const char *src, char *dst, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    unsigned acc = 0;
    int bits = 0;
    size_t o = 0;
    for (const char *p = src; p && *p && *p != '='; p++) {
        const char *pos = strchr(tbl, *p);
        if (!pos || o + 1 >= cap)
            return -1;
        acc = (acc << 6) | (unsigned)(pos - tbl);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            dst[o++] = (char)((acc >> bits) & 0xFF);
        }
    }
    dst[o] = '\0';
    return (int)o;
}

/* 令牌解析：先验 MAC 再解 payload base64url，最后按 JSON 对象读取，
 * 任何一步不合法即整体作废（未签名或篡改的令牌不得被当成有效断点）。 */
cJSON *resume_parse(const char *tok)
{
    if (!tok || !tok[0] || resume_verify(tok) != 0)
        return NULL;
    size_t plen = strlen(tok) - RESUME_MAC_B64_LEN;
    char *payload = (char *)AIRY_MALLOC(plen + 1);
    if (!payload)
        return NULL;
    __builtin_memcpy(payload, tok, plen);
    payload[plen] = '\0';
    size_t cap = plen / 4 * 3 + 4;
    char *raw = (char *)AIRY_MALLOC(cap);
    int n = raw ? run_unb64url(payload, raw, cap) : -1;
    AIRY_FREE(payload);
    cJSON *p = n > 0 ? cJSON_Parse(raw) : NULL;
    AIRY_FREE(raw);
    if (!p || !cJSON_IsObject(p)) {
        cJSON_Delete(p);
        return NULL;
    }
    return p;
}

/* 渲染单条已完成步骤；返回写入长度，<0 表示溢出/错误。 */
static int seed_step_line(const cJSON *s, char *dst, size_t cap)
{
    const char *tool = cJSON_GetStringValue(cJSON_GetObjectItem(s, "tool"));
    const char *brief = cJSON_GetStringValue(cJSON_GetObjectItem(s, "brief"));
    const char *why = cJSON_GetStringValue(cJSON_GetObjectItem(s, "why"));
    const cJSON *ok = cJSON_GetObjectItem(s, "ok");
    return snprintf(dst, cap, "- %s [%s] %s%s%s\n", tool ? tool : "?",
                    (cJSON_IsNumber(ok) && ok->valueint) ? "ok" : "failed", brief ? brief : "",
                    why ? " / 换路: " : "", why ? why : "");
}

/* 逐条追加已完成步骤；返回新偏移。 */
static size_t seed_render(const cJSON *steps, int n, char *buf, size_t cap, size_t o)
{
    for (int i = 0; i < n && o + 1 < cap; i++) {
        int w = seed_step_line(cJSON_GetArrayItem(steps, i), buf + o, cap - o);
        if (w < 0)
            break;
        o += (size_t)w < cap - o ? (size_t)w : cap - o - 1;
    }
    return o;
}

/* 续跑上下文渲染：把令牌还原成一条紧凑 user 消息——原始诉求、已完成步骤
 * 摘要、待续目标。只给「做到哪、还差什么」，不复制历史消息与工具全文，
 * 这是二次续跑 token 显著低于首次全量的机制保证。 */
char *run_seed_render(const cJSON *p)
{
    const char *prompt = cJSON_GetStringValue(cJSON_GetObjectItem(p, "prompt"));
    const char *pending = cJSON_GetStringValue(cJSON_GetObjectItem(p, "pending"));
    const cJSON *steps = cJSON_GetObjectItem(p, "steps");
    int n = cJSON_IsArray(steps) ? cJSON_GetArraySize(steps) : 0;
    size_t cap = 1024 + (prompt ? strlen(prompt) : 0) + (pending ? strlen(pending) : 0) +
                 (size_t)n * 256;
    char *buf = (char *)AIRY_MALLOC(cap);
    if (!buf)
        return NULL;

    int w = snprintf(buf, cap,
                     "【续跑】之前已执行成功的步骤已经生效，不要再次调用相同工具或相同参数。\n"
                     "原始诉求：%s\n已完成步骤：\n",
                     prompt ? prompt : "");
    size_t o = (w > 0 && (size_t)w < cap) ? (size_t)w : 0;
    o = seed_render(steps, n, buf, cap, o);
    if (pending && pending[0]) {
        snprintf(buf + o, cap - o,
                 "待续目标：%s\n"
                 "若上述已完成步骤已满足原始诉求，直接给出简短最终答复，不要再调用工具；"
                 "只有仍有未完成部分时才调用工具；若同一调用再次失败，必须换参数、换工具或询问用户。",
                 pending);
    } else {
        snprintf(buf + o, cap - o,
                 "请判断原始诉求是否已由上述步骤完成：若已完成，直接给出简短最终答复，"
                 "不要再调用工具；只有仍有未完成部分时才调用工具；"
                 "若同一调用再次失败，必须换参数、换工具或询问用户。");
    }
    return buf;
}

/* 首条 user 内容：令牌可用则以续跑摘要替代原始诉求；令牌损坏时退化为按原始
 * 诉求重新开始（失去断点但不阻断对话），并留下告警供排查。 */
static char *seed_content(loop_ctx_t *r)
{
    const char *tok = r->args->resume_token;
    if (tok && tok[0]) {
        cJSON *p = resume_parse(tok);
        char *c = p ? run_seed_render(p) : NULL;
        cJSON_Delete(p);
        if (c)
            return c;
        SVC_LOG_WARN("agent.run: resume_token unusable, falling back to prompt");
    }
    return AIRY_STRDUP(r->args->prompt ? r->args->prompt : "");
}

/* 以单条 user 消息建立初始消息集；content 所有权移交，失败时返回 -1。 */
static int run_seed_user(loop_ctx_t *r, char *content)
{
    r->messages = cJSON_CreateArray();
    cJSON *m0 = r->messages ? cJSON_CreateObject() : NULL;
    if (!m0 || !content) {
        AIRY_FREE(content);
        cJSON_Delete(r->messages);
        r->messages = NULL;
        return -1;
    }
    cJSON_AddItemToArray(r->messages, m0);
    cJSON_AddStringToObject(m0, "role", "user");
    cJSON_AddStringToObject(m0, "content", content);
    AIRY_FREE(content);
    return 0;
}

/* 初始消息集与台账入口锚点：history 非空则整体复制，否则以 prompt 构造
 * 首条 user 消息。入口记账取首条真实 user 消息——注入的 system 前置不算
 * 入口，否则被保护的是提示词样板而非用户诉求。 */
int run_seed(loop_ctx_t *r)
{
    const cJSON *h = r->args->history;
    const char *tok = r->args->resume_token;
    /* 有效续跑令牌优先于客户端历史：历史重发会把全量对话灌回上下文，
     * 令牌的压缩种子才是断点续跑的唯一来源。令牌损坏时仍走原有历史
     * 或原始诉求路径。 */
    if (tok && tok[0]) {
        cJSON *p = resume_parse(tok);
        char *content = p ? run_seed_render(p) : NULL;
        cJSON_Delete(p);
        if (!content)
            SVC_LOG_WARN("agent.run: resume_token unusable, falling back to history/prompt");
        if (content && run_seed_user(r, content) != 0)
            return -1;
    }
    if (!r->messages && h && cJSON_IsArray(h) && cJSON_GetArraySize(h) > 0)
        r->messages = cJSON_Duplicate(h, 1);
    if (!r->messages) {
        if (run_seed_user(r, seed_content(r)) != 0)
            return -1;
    }
    run_preamble(r->messages);
    cJSON *m = NULL;
    cJSON_ArrayForEach(m, r->messages) {
        cJSON *role = cJSON_GetObjectItem(m, "role");
        if (cJSON_IsString(role) && strcmp(role->valuestring, "user") == 0) {
            agent_ledger_add(&r->lg, "user",
                             cJSON_GetStringValue(cJSON_GetObjectItem(m, "content")), 0, m);
            break;
        }
    }
    return 0;
}

/* 定长字段装填：先按容量拷贝，再把末尾可能切半的多字节字符退掉。
 * 链事件与 trace 的单字段是固定 160 字节，字节级截断会把 UTF-8 切坏，
 * 下游按 JSON 严格解析时整条事件作废。 */
void run_fit(char *buf, size_t cap, const char *src)
{
    AIRY_STRNCPY_TERM(buf, src ? src : "", cap);
    buf[utf8_prefix_len(buf, strlen(buf))] = '\0';
}

/* base64url（无填充）：令牌会出现在 JSON 字段与 URL query 中，'+' '/' '='
 * 必须避开，否则调用方还得再转义一层。 */
char *run_b64url(const unsigned char *src, size_t n)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    char *out = (char *)AIRY_MALLOC((n + 2) / 3 * 4 + 1);
    if (!out)
        return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)src[i] << 16;
        if (i + 1 < n)
            v |= (unsigned)src[i + 1] << 8;
        if (i + 2 < n)
            v |= src[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        if (i + 1 < n)
            out[o++] = tbl[(v >> 6) & 63];
        if (i + 2 < n)
            out[o++] = tbl[v & 63];
    }
    out[o] = '\0';
    return out;
}

/* 已完成步骤摘要：只保留最近 keep 条，字段压到最小（工具名、成败、结果首
 * 段、换路原因），避免令牌膨胀成第二份历史。 */
static cJSON *resume_steps(const cJSON *trace, int keep)
{
    cJSON *steps = cJSON_CreateArray();
    if (!steps)
        return NULL;
    int n = cJSON_GetArraySize(trace);
    int start = n > keep ? n - keep : 0;
    for (int i = start; i < n; i++) {
        const cJSON *it = cJSON_GetArrayItem(trace, i);
        const cJSON *tool = cJSON_GetObjectItem(it, "tool");
        const cJSON *ok = cJSON_GetObjectItem(it, "ok");
        const cJSON *res = cJSON_GetObjectItem(it, "result");
        const cJSON *sr = cJSON_GetObjectItem(it, "switch_reason");
        cJSON *s = cJSON_CreateObject();
        if (!s)
            break;
        char brief[80];
        run_fit(brief, sizeof(brief), cJSON_IsString(res) ? res->valuestring : "");
        cJSON_AddStringToObject(s, "tool", cJSON_IsString(tool) ? tool->valuestring : "");
        cJSON_AddNumberToObject(s, "ok", (cJSON_IsNumber(ok) && ok->valueint != 0) ? 1 : 0);
        cJSON_AddStringToObject(s, "brief", brief);
        if (cJSON_IsString(sr)) {
            char why[80];
            run_fit(why, sizeof(why), sr->valuestring);
            cJSON_AddStringToObject(s, "why", why);
        }
        cJSON_AddItemToArray(steps, s);
    }
    return steps;
}

/* 续跑令牌载荷：做到哪（步骤摘要）+ 还差什么（待续正文）+ 原始诉求与计量。
 * 服务端无状态，客户端凭令牌原地续跑，无需重发全量历史。 */
static char *run_resume_pack(const loop_ctx_t *r, int keep)
{
    cJSON *p = cJSON_CreateObject();
    if (!p)
        return NULL;
    char prompt[AGENT_RUN_RESUME_TEXT_MAX + 1];
    char pending[AGENT_RUN_RESUME_TEXT_MAX + 1];
    run_fit(prompt, sizeof(prompt), r->args->prompt ? r->args->prompt : "");
    run_fit(pending, sizeof(pending), r->text ? r->text : "");
    cJSON_AddNumberToObject(p, "v", 1);
    cJSON_AddStringToObject(p, "sess", r->sess ? r->sess : "");
    cJSON_AddStringToObject(p, "prompt", prompt);
    cJSON_AddStringToObject(p, "pending", pending);
    cJSON *steps = resume_steps(r->trace, keep);
    if (steps)
        cJSON_AddItemToObject(p, "steps", steps);
    cJSON_AddNumberToObject(p, "used", r->out->rounds_used);
    cJSON_AddNumberToObject(p, "limit", r->out->rounds_limit);

    char *json = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);
    if (!json)
        return NULL;
    char *payload = run_b64url((const unsigned char *)json, strlen(json));
    AIRY_FREE(json);
    if (!payload)
        return NULL;
    char *tok = resume_sign(payload);
    AIRY_FREE(payload);
    return tok;
}

/* 续跑令牌生成（C-14）：成品受 TOKEN_MAX 硬约束。步骤摘要可裁剪，超限时
 * 先砍步骤数量再重编；砍到零仍放不下才放弃令牌（正文与 trace 不受影响）。 */
char *run_resume_emit(const loop_ctx_t *r)
{
    int keep = cJSON_GetArraySize(r->trace);
    if (keep > AGENT_RUN_RESUME_STEP_MAX)
        keep = AGENT_RUN_RESUME_STEP_MAX;
    for (;;) {
        char *tok = run_resume_pack(r, keep);
        if (tok && strlen(tok) <= AGENT_RUN_RESUME_TOKEN_MAX)
            return tok;
        AIRY_FREE(tok);
        if (keep == 0)
            return NULL;
        keep /= 2;
    }
}
