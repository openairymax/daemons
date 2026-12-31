// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_service_state.c
 * @brief Scheduler adaptive EMA state persistence (weight/success/latency/samples).
 */

#include "scheduler_service.h"
#include "platform.h"
#include "svc_logger.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#define SCHED_PID() ((long)_getpid())
#else
#include <unistd.h>
#define SCHED_PID() ((long)getpid())
#endif

#define SCHED_STATE_MAX_LINE 1024
static _Atomic unsigned long sched_tmp_seq;

static int sched_path(char *buf, size_t cap)
{
    const char *env = getenv("AIRY_SCHED_STATE_FILE");
    if (env && *env)
        return snprintf(buf, cap, "%s", env) < (int)cap ? 0 : -1;
    return snprintf(buf, cap, "%s/sched_agents.state", airy_runtime_dir()) < (int)cap ? 0 : -1;
}

static int next_token(char **p, char *out, size_t cap)
{
    char *s = *p;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    if (!*s)
        return -1;
    size_t n = 0;
    while (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') {
        if (n + 1 < cap)
            out[n++] = *s;
        s++;
    }
    out[n] = '\0';
    *p = s;
    return 0;
}

static int parse_u32(char *tok, uint32_t *out)
{
    char *end = NULL;
    unsigned long v = strtoul(tok, &end, 10);
    if (end == tok || *end || v > 0xffffffffUL)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_float(const char *tok, float lo, float hi, float *out)
{
    char *end = NULL;
    float v = strtof(tok, &end);
    if (end == tok || *end || v < lo || v > hi)
        return -1;
    *out = v;
    return 0;
}

static int sched_parse(const char *line, char *id, size_t id_cap, float *weight,
                             float *success, uint32_t *avg, uint32_t *samples)
{
    char buf[SCHED_STATE_MAX_LINE];
    char tok[64];
    char *p = buf;
    snprintf(buf, sizeof(buf), "%s", line);
    if (next_token(&p, id, id_cap) != 0 || !*id)
        return -1;
    if (next_token(&p, tok, sizeof(tok)) != 0 ||
        parse_float(tok, 0.0f, 1000.0f, weight) != 0)
        return -1;
    if (next_token(&p, tok, sizeof(tok)) != 0 ||
        parse_float(tok, 0.0f, 1.0f, success) != 0)
        return -1;
    if (next_token(&p, tok, sizeof(tok)) != 0 || parse_u32(tok, avg) != 0)
        return -1;
    if (next_token(&p, tok, sizeof(tok)) != 0 || parse_u32(tok, samples) != 0)
        return -1;
    if (next_token(&p, tok, sizeof(tok)) == 0)
        return -1;
    return 0;
}

int sched_lookup(const char *agent_id, float *weight, float *success, uint32_t *avg,
                       uint32_t *samples)
{
    char path[512];
    if (!agent_id || !*agent_id || sched_path(path, sizeof(path)) != 0)
        return -1;
    FILE *fp = fopen(path, "r");
    if (!fp)
        return -1;
    char line[SCHED_STATE_MAX_LINE];
    int found = -1;
    while (fgets(line, sizeof(line), fp)) {
        char id[SCHED_STATE_MAX_LINE];
        float w = 0.0f, s = 0.0f;
        uint32_t a = 0, n = 0;
        if (sched_parse(line, id, sizeof(id), &w, &s, &a, &n) != 0)
            continue;
        if (strcmp(id, agent_id) == 0) {
            if (weight)
                *weight = w;
            if (success)
                *success = s;
            if (avg)
                *avg = a;
            if (samples)
                *samples = n;
            found = 0;
            break;
        }
    }
    fclose(fp);
    return found;
}

int sched_store(const char *agent_id, float weight, float success, uint32_t avg,
                      uint32_t samples)
{
    char path[512];
    if (!agent_id || !*agent_id || sched_path(path, sizeof(path)) != 0)
        return -1;
    char tmp[600];
    unsigned long seq = atomic_fetch_add(&sched_tmp_seq, 1);
    if (snprintf(tmp, sizeof(tmp), "%s.%ld.%lu.tmp", path, SCHED_PID(), seq) >=
        (int)sizeof(tmp))
        return -1;
    FILE *in = fopen(path, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in)
            fclose(in);
        return -1;
    }
    char line[SCHED_STATE_MAX_LINE];
    if (in) {
        while (fgets(line, sizeof(line), in)) {
            char id[SCHED_STATE_MAX_LINE];
            float w, s;
            uint32_t a, n;
            if (sched_parse(line, id, sizeof(id), &w, &s, &a, &n) != 0)
                continue;
            if (strcmp(id, agent_id) == 0)
                continue;
            fputs(line, out);
            if (line[strlen(line) - 1] != '\n')
                fputc('\n', out);
        }
        fclose(in);
    }
    fprintf(out, "%s %.6f %.6f %u %u\n", agent_id, (double)weight, (double)success, avg, samples);
    fflush(out);
    fclose(out);
#ifdef _WIN32
    remove(path);
#endif
    if (rename(tmp, path) != 0) {
        remove(tmp);
        SVC_LOG_WARN("sched: failed to persist adaptive state to %s", path);
        return -1;
    }
    return 0;
}
