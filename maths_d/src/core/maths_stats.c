/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file maths_stats.c
 * @brief 数学服务纯 C 快速路径：描述性统计引擎与数学文本模式识别。
 *
 * 由 maths_service.c 按职责域拆出（原文件 552 行）：统计引擎（sum/mean/
 * max/min/median/variance/stddev）与 maths_d_recognize 模式识别不依赖
 * RPC/cJSON 事务状态，仅以纯值和字符串为输入，供 service 层与 gateway
 * 决策路径直接复用。
 */

#include "maths_service.h"
#include "expr/expr_eval.h"

#include "airy_memory.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* ==================== 统计引擎 ==================== */

/* mode：0 sum、1 mean、2 总体方差、3 标准差。四者共用同一趟求和，
 * 方差类再走一趟偏差平方和，避免逐 op 复制循环。 */
static void stats_moment(const double *v, size_t n, double *out, int mode)
{
    double a = 0.0;
    for (size_t i = 0; i < n; i++)
        a += v[i];
    if (mode == 0) {
        *out = a;
        return;
    }
    double mu = a / (double)n;
    if (mode == 1) {
        *out = mu;
        return;
    }
    double sq = 0.0;
    for (size_t i = 0; i < n; i++)
        sq += (v[i] - mu) * (v[i] - mu);
    *out = sq / (double)n;
    if (mode == 3)
        *out = sqrt(*out);
}

static void stats_extreme(const double *v, size_t n, double *out, int want_max)
{
    double m = v[0];
    for (size_t i = 1; i < n; i++)
        if (want_max ? (v[i] > m) : (v[i] < m))
            m = v[i];
    *out = m;
}

static int stats_median(const double *v, size_t n, double *out)
{
    double *tmp = (double *)AIRY_MALLOC(n * sizeof(double));
    if (!tmp)
        return -1;
    AIRY_MEMCPY(tmp, v, n * sizeof(double));
    /* 简单插入排序（n 通常很小；大数据量场景由上层分片） */
    for (size_t i = 1; i < n; i++) {
        double key = tmp[i];
        size_t j = i;
        while (j > 0 && tmp[j - 1] > key) {
            tmp[j] = tmp[j - 1];
            j--;
        }
        tmp[j] = key;
    }
    *out = (n % 2 == 1) ? tmp[n / 2] : (tmp[n / 2 - 1] + tmp[n / 2]) / 2.0;
    AIRY_FREE(tmp);
    return 0;
}

static int maths_stats_dispatch(const char *op, const double *v, size_t n,
                                double *out, char *err, size_t err_sz)
{
    if (!op || !v || n == 0 || !out || !err || err_sz == 0)
        return -1;

    if (strcmp(op, "sum") == 0)
        stats_moment(v, n, out, 0);
    else if (strcmp(op, "mean") == 0 || strcmp(op, "avg") == 0)
        stats_moment(v, n, out, 1);
    else if (strcmp(op, "max") == 0)
        stats_extreme(v, n, out, 1);
    else if (strcmp(op, "min") == 0)
        stats_extreme(v, n, out, 0);
    else if (strcmp(op, "median") == 0) {
        if (stats_median(v, n, out) != 0) {
            snprintf(err, err_sz, "out of memory");
            return -1;
        }
    } else if (strcmp(op, "variance") == 0 || strcmp(op, "var") == 0)
        stats_moment(v, n, out, 2);
    else if (strcmp(op, "stddev") == 0)
        stats_moment(v, n, out, 3);
    else {
        snprintf(err, err_sz, "unsupported stats op '%s'", op);
        return -1;
    }
    return 0;
}

int maths_d_stats(const char *op, const double *values, size_t count,
                  double *out_result, char *err_msg, size_t err_msg_size)
{
    return maths_stats_dispatch(op, values, count, out_result, err_msg,
                                err_msg_size);
}

/* ==================== 模式识别 ==================== */

/* 文本是否包含数学表达式特征：数字+运算符/函数名/括号/常量。
 * 用于 gateway 在送 LLM 前决策（决策结果记录 decision_reason 供审计）。 */
int maths_d_recognize(const char *text)
{
    if (!text || !text[0])
        return 0;

    size_t len = strlen(text);
    if (len > MATHS_MAX_EXPR_LEN)
        return 0;

    int has_digit = 0;
    int has_math_marker = 0;

    /* 常见数学函数名 */
    static const char *const funcs[] = {
        "sqrt(", "sin(", "cos(", "tan(", "asin(", "acos(", "atan(", "exp(",
        "log(", "ln(", "abs(", "floor(", "ceil(", "round(", "pow(", "min(",
        "max(", "factorial(", "cbrt(", "sign(", "mod(", "atan2(",
    };

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (isdigit(c))
            has_digit = 1;
    }

    if (!has_digit)
        return 0;

    /* 纯数字（单个数值）也算简单表达式 */
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (strchr("+-*/^%!()=,", (int)c)) {
            has_math_marker = 1;
            break;
        }
        if (c == ' ' || c == '\t')
            continue;
        if (strncmp(text + i, "pi", 2) == 0 || strncmp(text + i, "e^", 2) == 0) {
            has_math_marker = 1;
            break;
        }
    }
    if (!has_math_marker) {
        /* 纯数字（单个数值，如 "42" / "3.14"）也视为简单表达式 */
        int all_numeric = 1;
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)text[i];
            if (!(isdigit(c) || c == '.' || c == ' ' || c == '\t' ||
                  c == '-' || c == '+')) {
                all_numeric = 0;
                break;
            }
        }
        if (all_numeric)
            has_math_marker = 1;
    }
    if (!has_math_marker) {
        for (size_t f = 0; f < sizeof(funcs) / sizeof(funcs[0]); f++) {
            if (strstr(text, funcs[f])) {
                has_math_marker = 1;
                break;
            }
        }
    }

    return has_math_marker;
}
