// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_service_state.c
 * @brief Scheduler adaptive EMA state persistence (weight/success/latency/samples).
 */

#include "scheduler_service.h"
#include "platform.h"
#include "svc_logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCHED_STATE_MAX_LINE 1024

static int sched_state_path(char *buf, size_t cap)
{
    const char *env = getenv("AIRY_SCHED_STATE_FILE");
    if (env && *env)
        return snprintf(buf, cap, "%s", env) < (int)cap ? 0 : -1;
    return snprintf(buf, cap, "%s/sched_agents.state", airy_runtime_dir()) < (int)cap ? 0 : -1;
}

static int sched_state_parse(const char *line, char *id, size_t id_cap, float *weight,
                             float *success, uint32_t *avg, uint32_t *samples)
{
    char extra = 0;
    if (sscanf(line, "%1023s %f %f %u %u %c", id, weight, success, avg, samples, &extra) != 5)
        return -1;
    if (!*id || *weight < 0.0f || *weight > 1000.0f || *success < 0.0f || *success > 1.0f)
        return -1;
    return 0;
}

int sched_state_lookup(const char *agent_id, float *weight, float *success, uint32_t *avg,
                       uint32_t *samples)
{
    char path[512];
    if (!agent_id || !*agent_id || sched_state_path(path, sizeof(path)) != 0)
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
        if (sched_state_parse(line, id, sizeof(id), &w, &s, &a, &n) != 0)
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

int sched_state_store(const char *agent_id, float weight, float success, uint32_t avg,
                      uint32_t samples)
{
    char path[512];
    if (!agent_id || !*agent_id || sched_state_path(path, sizeof(path)) != 0)
        return -1;
    char tmp[560];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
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
            if (sched_state_parse(line, id, sizeof(id), &w, &s, &a, &n) != 0)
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
