/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file maths_funcs.c
 * @brief 数学内置函数表（名字 → 实现 / arity）。
 *
 * 从 expr_eval.c 拆出：表是数据，文法在解析器；两者变更原因不同，合成
 * 一个文件时每次加函数都要改解析器所在的 TU。
 *
 * 覆盖初等函数（单参数，走 fn1 表）与多参数/特殊函数（走 arity 约定：
 * min/max/pow/atan2/mod/remainder 为 2，log 为 -2 走函数调用路径，
 * factorial 为 1 但由解析器做特殊处理）。
 */

#include "maths_funcs.h"

#include <math.h>
#include <string.h>

/* MSVC /O2(/Oi) 会把 sqrt/sin 等 libm 符号 intrinsic 化，取地址不再是
 * 常量表达式 → 静态函数指针表 C2099（#122 实证 expr_eval.c(145,29)）。
 * pragma function 让其回落真实函数地址；须在文件作用域（函数内会触发
 * C2156），且仅 MSVC 需要（clang 对未知 pragma 告警，故守卫）。该表随
 * 拆分迁到本 TU，pragma 必须同迁——留在原处不再覆盖任何取地址点。 */
#ifdef _MSC_VER
#pragma function(sqrt, sin, cos, tan, asin, acos, atan, exp, log, log10, log2, fabs, floor, ceil, round, sinh, cosh, tanh, cbrt)
#endif

static double maths_sign(double x)
{
    return x < 0.0 ? -1.0 : (x > 0.0 ? 1.0 : 0.0);
}

int maths_fn_lookup(const char *name, size_t nlen,
                    double (**out_fn1)(double), int *out_arity)
{
    struct fn1 {
        const char *name;
        double (*fn)(double);
    };
    static const struct fn1 tbl1[] = {
        { "sqrt", sqrt },       { "sin", sin },     { "cos", cos },
        { "tan", tan },         { "asin", asin },   { "acos", acos },
        { "atan", atan },       { "exp", exp },     { "ln", log },
        { "log10", log10 },     { "log2", log2 },   { "abs", fabs },
        { "floor", floor },     { "ceil", ceil },   { "round", round },
        { "sign", maths_sign }, { "sinh", sinh },   { "cosh", cosh },
        { "tanh", tanh },       { "cbrt", cbrt },
    };

    for (size_t i = 0; i < sizeof(tbl1) / sizeof(tbl1[0]); i++) {
        if (strlen(tbl1[i].name) == nlen && strncmp(tbl1[i].name, name, nlen) == 0) {
            *out_fn1 = tbl1[i].fn;
            *out_arity = 1;
            return 0;
        }
    }

    struct fn2 {
        const char *name;
        int arity;
    };
    static const struct fn2 tbl2[] = {
        { "min", 2 },   { "max", 2 },   { "pow", 2 },    { "log", -2 },
        { "atan2", 2 }, { "mod", 2 },   { "remainder", 2 }, { "factorial", 1 },
    };
    for (size_t i = 0; i < sizeof(tbl2) / sizeof(tbl2[0]); i++) {
        if (strlen(tbl2[i].name) == nlen && strncmp(tbl2[i].name, name, nlen) == 0) {
            *out_fn1 = NULL;
            *out_arity = tbl2[i].arity;
            return 0;
        }
    }

    (void)out_fn1;
    return -1;
}
