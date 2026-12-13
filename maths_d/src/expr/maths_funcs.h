/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file maths_funcs.h
 * @brief 数学内置函数表：名字 → 实现，供求值器解析调用点。
 *
 * 与 expr_eval.c（文法）分开承载的理由是两者的变更驱动不同：文法随语法
 * 扩展（新运算符、优先级调整）变化，本表随数学覆盖面变化（新增初等函数、
 * 调整 arity 约定）。合在一处时，加一个函数就要动解析器的文件，改动面与
 * 风险面都被放大；分开后本表是纯数据，可单独复核「有哪些函数、各自几个
 * 参数」。
 */

#ifndef MATHS_FUNCS_H
#define MATHS_FUNCS_H

#include <stddef.h>

/**
 * @brief 按名字查表。
 *
 * @param name     标识符（不要求 NUL 结尾，按 @p nlen 比较）
 * @param nlen     标识符长度
 * @param out_fn1  单参数函数指针；多参数或特殊函数置 NULL
 * @param out_arity 参数个数；-2 表示已知但需走函数调用路径
 * @return 0 命中；-1 未知名（调用方按变量/常量继续尝试）
 */
int maths_fn_lookup(const char *name, size_t nlen,
                    double (**out_fn1)(double), int *out_arity);

#endif /* MATHS_FUNCS_H */
