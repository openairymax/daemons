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

#include "airy_b64url.h"
#include "airy_secret.h"
#include "platform_misc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 历史判定只看非 system 消息：工具契约与记忆上下文由机制侧注入，
 * 不构成「本次请求携带了历史」。 */
static int run_has_turns(const cJSON *msgs)
{
    const cJSON *m = NULL;
    int users = 0;

    cJSON_ArrayForEach(m, msgs)
    {
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)m, "role"));
        if (!role || strcmp(role, "system") == 0)
            continue;
        if (strcmp(role, "user") != 0)
            return 1;
        if (++users > 1)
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

/* ---- 续跑令牌完整性 ----
 * 令牌形状 `<payload_b64><mac_b64>`（22 字符 base64url MAC），签名/校验
 * 与密钥管理收敛在 commons airy_secret/airy_sha256/airy_b64url 机制件。
 * 密钥优先取 AIRY_RESUME_SECRET（>=16 字节，供多实例/测试共享），否则
 * 落盘数据目录 agentrt/state/resume_secret（首次随机生成、0600），重启
 * 后仍可校验旧令牌；数据目录不可用时退化为进程内随机密钥。 */
static airy_once_t g_resume_key_once = AIRY_ONCE_INIT;
static unsigned char g_resume_key[AIRY_SECRET_KEY_LEN];

static void resume_key_init(void)
{
    airy_secret_key("AIRY_RESUME_SECRET", "agentrt/state/resume_secret", g_resume_key);
}

static const unsigned char *resume_key(void)
{
    airy_call_once(&g_resume_key_once, resume_key_init);
    return g_resume_key;
}

/* 令牌解析：先验 MAC 再解 payload base64url，最后按 JSON 对象读取，
 * 任何一步不合法即整体作废（未签名或篡改的令牌不得被当成有效断点）。 */
cJSON *resume_parse(const char *tok)
{
    if (!tok || !tok[0] || airy_tok_verify(resume_key(), tok) != 0)
        return NULL;
    size_t plen = strlen(tok) - AIRY_TOK_MAC_B64;
    char *payload = (char *)AIRY_MALLOC(plen + 1);
    if (!payload)
        return NULL;
    __builtin_memcpy(payload, tok, plen);
    payload[plen] = '\0';
    size_t cap = plen / 4 * 3 + 4;
    char *raw = (char *)AIRY_MALLOC(cap);
    int n = raw ? airy_b64url_dec(payload, raw, cap) : -1;
    AIRY_FREE(payload);
    cJSON *p = n > 0 ? cJSON_Parse(raw) : NULL;
    AIRY_FREE(raw);
    if (!p || !cJSON_IsObject(p)) {
        cJSON_Delete(p);
        return NULL;
    }
    return p;
}

int resume_usage(const char *tok, int *used, uint64_t *tokens)
{
    cJSON *p = resume_parse(tok);
    const cJSON *u;
    const cJSON *t;
    if (!p)
        return 0;
    u = cJSON_GetObjectItem(p, "used");
    t = cJSON_GetObjectItem(p, "tokens");
    if (used)
        *used = (cJSON_IsNumber(u) && u->valuedouble > 0) ? (int)u->valuedouble : 0;
    if (tokens)
        *tokens = (cJSON_IsNumber(t) && t->valuedouble > 0) ? (uint64_t)t->valuedouble : 0;
    cJSON_Delete(p);
    return 1;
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

/* 向消息集追加一条 user 消息；必要时创建消息集，content 所有权移交。 */
static int seed_add_user(loop_ctx_t *r, char *content)
{
    cJSON *m0 = content ? cJSON_CreateObject() : NULL;
    if (!m0 || !content) {
        AIRY_FREE(content);
        return -1;
    }
    if (!r->messages)
        r->messages = cJSON_CreateArray();
    if (!r->messages) {
        cJSON_Delete(m0);
        return -1;
    }
    cJSON_AddStringToObject(m0, "role", "user");
    cJSON_AddStringToObject(m0, "content", content);
    cJSON_AddItemToArray(r->messages, m0);
    AIRY_FREE(content);
    return 0;
}

static int seed_has_user(const cJSON *msgs)
{
    const cJSON *m = NULL;
    cJSON_ArrayForEach(m, msgs) {
        const cJSON *role = cJSON_GetObjectItem(m, "role");
        if (cJSON_IsString(role) && strcmp(role->valuestring, "user") == 0)
            return 1;
    }
    return 0;
}

/* 初始消息集与台账入口锚点：history 非空则整体复制，并按角色补齐缺失的
 * user 消息（记忆召回只注入 system 时仍需保留本轮 prompt）；用户输入
 * 无条件进入请求。入口记账取首条真实 user 消息——注入的 system 前置不算
 * 入口，否则被保护的是提示词样板而非用户诉求。 */
/* 有效续跑令牌优先于客户端历史：历史重发会把全量对话灌回上下文，
 * 令牌的压缩种子才是断点续跑的唯一来源。令牌损坏时仍走原有历史
 * 或原始诉求路径。 */
static int seed_resume(loop_ctx_t *r, const char *tok)
{
    if (!tok || !tok[0])
        return 0;
    cJSON *p = resume_parse(tok);
    char *content = p ? run_seed_render(p) : NULL;
    cJSON_Delete(p);
    if (!content) {
        SVC_LOG_WARN("agent.run: resume_token unusable, falling back to history/prompt");
        return 0;
    }
    return run_seed_user(r, content);
}

int run_seed(loop_ctx_t *r)
{
    const cJSON *h = r->args->history;
    if (seed_resume(r, r->args->resume_token) != 0)
        return -1;
    if (!r->messages && h && cJSON_IsArray(h) && cJSON_GetArraySize(h) > 0)
        r->messages = cJSON_Duplicate(h, 1);
    if (!r->messages || !seed_has_user(r->messages)) {
        if (seed_add_user(r, seed_content(r)) != 0)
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
    cJSON_AddNumberToObject(p, "tokens", (double)(r->resume_tokens + r->out->tokens));

    char *json = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);
    if (!json)
        return NULL;
    char *payload = airy_b64url_enc((const unsigned char *)json, strlen(json));
    AIRY_FREE(json);
    if (!payload)
        return NULL;
    char *tok = airy_tok_sign(resume_key(), payload);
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